// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// JSON string literals, free of glaze: what a target that writes a little JSON by hand reaches for without
/// taking in the control API's whole JSON (Json.hpp, which includes this).

#include <string>
#include <string_view>

namespace vtcontrol
{

/// @param text Arbitrary bytes.
/// @return `text` with every invalid UTF-8 sequence replaced by U+FFFD, so that it can sit in a JSON string.
[[nodiscard]] std::string toValidUtf8(std::string_view text);

/// @param text Arbitrary bytes, e.g. a pane's text with ESC and NUL in it.
/// @return A JSON string literal, quotes included: invalid UTF-8 becomes U+FFFD and every control
///         character is escaped, so the document stays valid whatever the pane printed.
[[nodiscard]] std::string quoteJsonString(std::string_view text);

} // namespace vtcontrol
