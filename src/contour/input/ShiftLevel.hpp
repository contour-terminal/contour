// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>

namespace contour::input
{

/// Which Shift level of a key is asked about.
enum class ShiftLevel : uint8_t
{
    Unshifted = 0, //!< The key as pressed alone.
    Shifted,       //!< The key with Shift held.
};

} // namespace contour::input
