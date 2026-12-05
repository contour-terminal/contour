// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <vtbackend/core/Primitives.hpp>

#include <vtrasterizer/TextureAtlas.hpp>

#include <optional>

namespace vtrasterizer
{

/// Tells whether a codepoint from Symbols for Legacy Computing (U+1FB00..U+1FBFF) or its
/// supplement (U+1CC00..U+1CEBF) is drawn by legacyComputingGlyph(), not taken from a font.
///
/// Covers only what this module draws; the older U+1FB00..U+1FBAF and U+1FBF0..U+1FBF9 glyphs
/// stay with BoxDrawingRenderer. Everything else in the two blocks stays on the font path.
/// @param codepoint The codepoint to test.
/// @return Whether legacyComputingGlyph() draws it.
[[nodiscard]] bool isLegacyComputingGlyph(char32_t codepoint) noexcept;

/// Draws a legacy computing glyph into a single-channel coverage tile.
///
/// Mosaics, box lines and arcs are drawn relative to the cell so that they join their neighbours;
/// pictures (sprites, faces, rockets) keep their proportions in the cell's centred square.
/// @param codepoint The codepoint to draw.
/// @param size The tile size in pixels.
/// @param lineThickness The light box-drawing line thickness in pixels.
/// @return The tile, top row last (the atlas convention), or nullopt if
///         isLegacyComputingGlyph(codepoint) is false.
[[nodiscard]] std::optional<atlas::Buffer> legacyComputingGlyph(char32_t codepoint,
                                                                vtbackend::ImageSize size,
                                                                int lineThickness);

} // namespace vtrasterizer
