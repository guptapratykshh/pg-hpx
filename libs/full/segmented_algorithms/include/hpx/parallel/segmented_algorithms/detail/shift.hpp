//  Copyright (c) 2027 Pratyksh Gupta
//
//  SPDX-License-Identifier: BSL-1.0
//  Distributed under the Boost Software License, Version 1.0. (See accompanying
//  file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)

#pragma once

#include <hpx/config.hpp>
#include <hpx/modules/algorithms.hpp>
#include <hpx/modules/async_local.hpp>
#include <hpx/modules/errors.hpp>
#include <hpx/parallel/segmented_algorithms/detail/capture_dispatch.hpp>
#include <hpx/parallel/segmented_algorithms/detail/dispatch.hpp>
#include <hpx/parallel/segmented_algorithms/detail/transfer.hpp>

#if defined(HPX_HAVE_TEXTUAL_STD_INCLUDES)
#include <algorithm>
#include <cstddef>
#include <exception>
#include <iterator>
#include <list>
#include <type_traits>
#include <utility>
#include <vector>
#endif

namespace hpx::parallel::detail {

    /// Shift one partition locally. The local algorithm preserves the
    /// overlapping source and may use multiple cores for a parallel policy.
    HPX_CXX_EXPORT template <typename LocalIter, bool Right>
    struct shift_local_chunk
      : algorithm<shift_local_chunk<LocalIter, Right>, std::size_t>
    {
        using raw_iterator =
            typename hpx::traits::segmented_local_iterator_traits<
                LocalIter>::local_raw_iterator;

        shift_local_chunk()
          : algorithm<shift_local_chunk<LocalIter, Right>, std::size_t>(
                "shift_local_chunk")
        {
        }

        template <typename ExPolicy>
        static std::size_t sequential(ExPolicy, raw_iterator first,
            raw_iterator last, raw_iterator destination)
        {
            std::size_t const count =
                static_cast<std::size_t>(std::distance(first, last));
            if constexpr (Right)
                std::move_backward(first, last, destination);
            else
                std::move(first, last, destination);
            return count;
        }

        template <typename ExPolicy>
        static std::size_t parallel(ExPolicy policy, raw_iterator first,
            raw_iterator last, raw_iterator destination)
        {
            std::size_t const count =
                static_cast<std::size_t>(std::distance(first, last));
            if constexpr (Right)
            {
                auto const n = std::distance(last, destination);
                hpx::shift_right(policy, first, destination, n);
            }
            else
            {
                auto const n = std::distance(destination, first);
                hpx::shift_left(policy, destination, last, n);
            }
            return count;
        }
    };

    /// When the shift fits in every participating partition, only its
    /// boundary values need transport. Save them before the local moves,
    /// execute those moves concurrently, then write the saved boundaries.
    HPX_CXX_EXPORT template <bool Right, typename ExPolicy, typename SegIter>
    bool shift_by_partition(
        ExPolicy const& policy, SegIter first, SegIter last, std::size_t n)
    {
        using traits = hpx::traits::segmented_iterator_traits<SegIter>;
        using local_iterator = typename traits::local_iterator;
        using value_type = typename std::iterator_traits<SegIter>::value_type;
        using difference_type =
            typename std::iterator_traits<local_iterator>::difference_type;

        auto ranges = make_partition_ranges(first, last);
        if (ranges.empty())
        {
            return true;
        }
        if (ranges.size() == 1)
        {
            auto const& range = ranges.front();
            auto source_first = range.first;
            auto source_last = range.last;
            if constexpr (Right)
                std::advance(source_last, -static_cast<difference_type>(n));
            else
                std::advance(source_first, static_cast<difference_type>(n));
            dispatch(range.partition_id,
                shift_local_chunk<local_iterator, Right>{}, policy,
                std::false_type{}, source_first, source_last,
                Right ? range.last : range.first);
            return true;
        }
        if (n > (std::min) (std::size_t{1024},
                    max_capture_batch_elements<value_type, value_type>()) ||
            std::any_of(ranges.begin(), ranges.end(), [n](auto const& range) {
                return static_cast<std::size_t>(
                           std::distance(range.first, range.last)) <= n;
            }))
        {
            return false;
        }

        std::vector<hpx::future<collected_partition_values<value_type>>>
            captures;
        std::vector<hpx::future<std::size_t>> local_moves;
        std::vector<hpx::future<std::size_t>> boundary_moves;
        captures.reserve(ranges.size() - 1);
        local_moves.reserve(ranges.size());
        boundary_moves.reserve(ranges.size() - 1);

        auto wait_and_check = [](auto& operations) {
            if (hpx::wait_all_nothrow(operations))
            {
                std::list<std::exception_ptr> errors;
                util::detail::handle_remote_exceptions<
                    std::decay_t<ExPolicy>>::call(operations, errors);
                if (!errors.empty())
                {
                    throw hpx::exception_list(HPX_MOVE(errors));
                }
                for (auto& operation : operations)
                {
                    if (operation.has_exception())
                    {
                        operation.get();
                    }
                }
            }
        };

        hpx::detail::try_catch_exception_ptr(
            [&] {
                for (std::size_t i = Right ? 0 : 1;
                    i < ranges.size() - (Right ? 1 : 0); ++i)
                {
                    auto source_first =
                        Right ? ranges[i].last : ranges[i].first;
                    if constexpr (Right)
                        std::advance(
                            source_first, -static_cast<difference_type>(n));
                    auto source_last = Right ? ranges[i].last : source_first;
                    if constexpr (!Right)
                        std::advance(
                            source_last, static_cast<difference_type>(n));
                    std::vector<indexed_partition_range<local_iterator>>
                        request{{0,
                            {ranges[i].partition_id, source_first,
                                source_last}}};
                    captures.push_back(
                        capture_move_async<value_type, local_iterator>(
                            ranges[i].partition_id, HPX_MOVE(request)));
                }
                auto saved = get_capture_results<ExPolicy>(HPX_MOVE(captures));

                for (auto const& range : ranges)
                {
                    auto source_first = range.first;
                    auto source_last = range.last;
                    if constexpr (Right)
                        std::advance(
                            source_last, -static_cast<difference_type>(n));
                    else
                        std::advance(
                            source_first, static_cast<difference_type>(n));
                    local_moves.push_back(dispatch_async(range.partition_id,
                        shift_local_chunk<local_iterator, Right>{}, policy,
                        std::false_type{}, source_first, source_last,
                        Right ? range.last : range.first));
                }
                wait_and_check(local_moves);

                for (std::size_t i = 0; i + 1 < ranges.size(); ++i)
                {
                    std::size_t const destination_index = Right ? i + 1 : i;
                    auto destination = ranges[destination_index].first;
                    if constexpr (!Right)
                    {
                        auto const len =
                            std::distance(ranges[destination_index].first,
                                ranges[destination_index].last);
                        std::advance(
                            destination, len - static_cast<difference_type>(n));
                    }
                    boundary_moves.push_back(
                        dispatch_async(ranges[destination_index].partition_id,
                            captured_move<local_iterator, local_iterator>{},
                            policy, std::true_type{}, HPX_MOVE(saved[i].values),
                            destination));
                }
                wait_and_check(boundary_moves);
            },
            [&](std::exception_ptr error) {
                wait_for_started(captures);
                wait_for_started(local_moves);
                wait_for_started(boundary_moves);
                std::rethrow_exception(HPX_MOVE(error));
            });
        return true;
    }
}    // namespace hpx::parallel::detail
