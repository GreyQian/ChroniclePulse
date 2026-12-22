#include "storage/crc32c.hpp"

#include <array>
#include <cstring>

#if defined(__x86_64__) || defined(_M_X64)
#include <nmmintrin.h>
#endif

namespace chroniclepulse::detail {

namespace {

constexpr std::array<uint32_t, 256> make_crc32c_table() noexcept {
    constexpr uint32_t kPoly = 0x82F63B78U;
    std::array<uint32_t, 256> table{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t crc = i;
        for (int j = 0; j < 8; ++j) {
            if ((crc & 1U) != 0U) {
                crc = (crc >> 1U) ^ kPoly;
            } else {
                crc >>= 1U;
            }
        }
        table[i] = crc;
    }
    return table;
}

inline constexpr auto kCrc32cTable = make_crc32c_table();

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
__attribute__((target("sse4.2")))
uint32_t crc32c_sse42(const void* data, size_t len, uint32_t init) noexcept {
    const auto* ptr = static_cast<const uint8_t*>(data);
    uint64_t crc = static_cast<uint64_t>(~init);

    while (len > 0 && (reinterpret_cast<uintptr_t>(ptr) & 7U) != 0U) {
        crc = _mm_crc32_u8(static_cast<uint32_t>(crc), *ptr);
        ++ptr;
        --len;
    }

    while (len >= 8) {
        uint64_t chunk = 0;
        std::memcpy(&chunk, ptr, sizeof(chunk));
        crc = _mm_crc32_u64(crc, chunk);
        ptr += 8;
        len -= 8;
    }

    while (len >= 4) {
        uint32_t chunk = 0;
        std::memcpy(&chunk, ptr, sizeof(chunk));
        crc = _mm_crc32_u32(static_cast<uint32_t>(crc), chunk);
        ptr += 4;
        len -= 4;
    }

    while (len > 0) {
        crc = _mm_crc32_u8(static_cast<uint32_t>(crc), *ptr);
        ++ptr;
        --len;
    }

    return static_cast<uint32_t>(~crc);
}
#endif

}  // namespace

bool crc32c_has_hardware_support() noexcept {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    static const bool kSupported = []() noexcept {
        __builtin_cpu_init();
        return __builtin_cpu_supports("sse4.2") != 0;
    }();
    return kSupported;
#else
    return false;
#endif
}

uint32_t crc32c_software(const void* data, size_t len, uint32_t init) noexcept {
    const auto* ptr = static_cast<const uint8_t*>(data);
    uint32_t crc = ~init;
    for (size_t i = 0; i < len; ++i) {
        crc = kCrc32cTable[(crc ^ ptr[i]) & 0xFFU] ^ (crc >> 8U);
    }
    return ~crc;
}

uint32_t crc32c(const void* data, size_t len, uint32_t init) noexcept {
    if (len == 0) {
        return init;
    }
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    if (crc32c_has_hardware_support()) {
        return crc32c_sse42(data, len, init);
    }
#endif
    return crc32c_software(data, len, init);
}

}  // namespace chroniclepulse::detail
