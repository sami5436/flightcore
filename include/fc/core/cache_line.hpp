#pragma once

// Cache line size used to keep data written by different threads apart.
//
// std::hardware_destructive_interference_size exists, but GCC warns when it is
// used in a header (its value can change between compiler flags, which would
// break the ABI). A fixed constant avoids that. Apple Silicon moves memory
// between cores in 128-byte units, so we pad to 128 there and 64 elsewhere.

#include <cstddef>

namespace fc::core {

#if defined(__APPLE__) && defined(__aarch64__)
inline constexpr std::size_t kCacheLineSize = 128;
#else
inline constexpr std::size_t kCacheLineSize = 64;
#endif

}  // namespace fc::core
