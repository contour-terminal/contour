// SPDX-License-Identifier: Apache-2.0
#include <crispy/EnumIndexed.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <string_view>

namespace
{
enum class Colour : uint8_t
{
    Red = 0,
    Green,
    Blue,
};

struct ColourRow
{
    Colour colour;
    std::string_view name;
};

constexpr auto InOrder = std::array {
    ColourRow { .colour = Colour::Red, .name = "red" },
    ColourRow { .colour = Colour::Green, .name = "green" },
    ColourRow { .colour = Colour::Blue, .name = "blue" },
};

constexpr auto Swapped = std::array {
    ColourRow { .colour = Colour::Red, .name = "red" },
    ColourRow { .colour = Colour::Blue, .name = "blue" },
    ColourRow { .colour = Colour::Green, .name = "green" },
};

constexpr auto Shifted = std::array {
    ColourRow { .colour = Colour::Green, .name = "green" },
    ColourRow { .colour = Colour::Blue, .name = "blue" },
};
} // namespace

static_assert(crispy::isIndexedByEnumerator(InOrder, &ColourRow::colour));
static_assert(!crispy::isIndexedByEnumerator(Swapped, &ColourRow::colour));
static_assert(!crispy::isIndexedByEnumerator(Shifted, &ColourRow::colour));
static_assert(crispy::isIndexedByEnumerator(std::array<ColourRow, 0> {}, &ColourRow::colour));

TEST_CASE("isIndexedByEnumerator: row i must name the enumerator of value i", "[crispy]")
{
    CHECK(crispy::isIndexedByEnumerator(InOrder, &ColourRow::colour));
    CHECK_FALSE(crispy::isIndexedByEnumerator(Swapped, &ColourRow::colour));
    CHECK(crispy::isIndexedByEnumerator(InOrder, [](ColourRow const& row) { return row.colour; }));
}
