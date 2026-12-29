// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// How PipedProcessRunner reads its processes' pipes, the same on POSIX and Windows. Private: shared by the
/// platform implementations only.

#include <cstddef>

namespace vtpty
{

/// How much one read takes from one pipe.
inline constexpr auto ReadChunkSize = std::size_t { 64 } * 1024;

/// How many reads one pipe may complete in one round, so that a process writing without pause cannot keep
/// the runner from its deadlines and its other processes.
inline constexpr auto ReadChunksPerRound = 16;

} // namespace vtpty
