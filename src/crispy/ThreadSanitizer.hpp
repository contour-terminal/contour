// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// Whether a translation unit is built with ThreadSanitizer: GCC says so with `__SANITIZE_THREAD__`, clang
/// with `__has_feature(thread_sanitizer)`. The one place that asks, so that no header spells the two
/// compilers' tests again.

#ifdef __SANITIZE_THREAD__
    #define CRISPY_THREAD_SANITIZER
#endif
#ifdef __has_feature
    #if __has_feature(thread_sanitizer)
        #define CRISPY_THREAD_SANITIZER
    #endif
#endif

namespace crispy
{

#ifdef CRISPY_THREAD_SANITIZER
/// Whether this translation unit is built with ThreadSanitizer.
inline constexpr auto IsThreadSanitized = true;
#else
/// Whether this translation unit is built with ThreadSanitizer.
inline constexpr auto IsThreadSanitized = false;
#endif

} // namespace crispy
