// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <cstddef>
#include <functional>
#include <ranges>
#include <type_traits>
#include <utility>

namespace crispy
{

/// Whether a row table may be looked up by an enumerator's value: row `i` names the enumerator whose
/// value is `i`. Meant for a `static_assert` beside the table, so a row added out of order fails to compile
/// rather than answering for its neighbour.
/// @param rows The table, one row per enumerator.
/// @param enumerator The row's member naming its enumerator, e.g. `&Row::error`, or any projection.
/// @return Whether every row sits at the index of its enumerator's value.
template <std::ranges::random_access_range Rows, typename Projection>
    requires std::is_enum_v<std::remove_cvref_t<
        std::invoke_result_t<Projection const&, std::ranges::range_reference_t<Rows const>>>>
[[nodiscard]] constexpr bool isIndexedByEnumerator(Rows const& rows, Projection const& enumerator) noexcept
{
    return std::ranges::all_of(
        std::views::iota(std::size_t { 0 }, std::ranges::size(rows)), [&](std::size_t index) {
            auto const value = std::to_underlying(
                std::invoke(enumerator, std::ranges::begin(rows)[static_cast<std::ptrdiff_t>(index)]));
            return std::cmp_equal(value, index);
        });
}

} // namespace crispy
