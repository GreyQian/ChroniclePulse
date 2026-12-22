#pragma once

#include <cstdint>

namespace chroniclepulse {

inline constexpr uint32_t kLibraryVersionMajor = 0;
inline constexpr uint32_t kLibraryVersionMinor = 1;
inline constexpr uint32_t kLibraryVersionPatch = 0;

inline constexpr uint32_t kFormatVersion = 1;
inline constexpr uint32_t kEndianMarker = 0x01020304U;

inline constexpr std::size_t kCacheLineSize = 64;
inline constexpr std::size_t kPageSize = 4096;
inline constexpr std::size_t kRecordAlignment = 8;
inline constexpr std::size_t kSegmentHeaderSize = 4096;
inline constexpr std::size_t kRecordHeaderSize = 32;
inline constexpr std::size_t kSealReserveSize = 32;
inline constexpr std::size_t kMinSegmentSize = 64ULL * 1024ULL;
inline constexpr std::size_t kDefaultSegmentSize = 64ULL * 1024ULL * 1024ULL;
inline constexpr std::size_t kDefaultMaxMessageSize = 4ULL * 1024ULL * 1024ULL;
inline constexpr uint32_t kDefaultIndexSpacing = 64;

}  // namespace chroniclepulse
