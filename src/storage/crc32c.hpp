#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__SSE4_2__) && (defined(__x86_64__) || defined(_M_X64))
#include <nmmintrin.h>
#endif

namespace chroniclepulse::detail {

[[nodiscard]] uint32_t crc32c_software(const void* data, size_t len, uint32_t init = 0) noexcept;
[[nodiscard]] uint32_t crc32c(const void* data, size_t len, uint32_t init = 0) noexcept;
[[nodiscard]] uint32_t crc32c_record_header_slow(uint64_t state_word,
                                                 uint64_t sequence,
                                                 uint32_t payload_crc,
                                                 uint64_t aux) noexcept;
[[nodiscard]] bool crc32c_has_hardware_support() noexcept;
[[nodiscard]] bool crc32c_has_pclmul_support() noexcept;
[[nodiscard]] bool crc32c_has_vpclmul_support() noexcept;

// Header-inline fast path for small buffers (<= 64 B): unrolled branchless SSE4.2
// crc32q/l/w/b with zero alignment loop, zero XMM/VEX state, and zero cross-TU call.
// Buffers > 64 B delegate directly to crc32c() (AVX2+VPCLMULQDQ / PCLMULQDQ).
[[nodiscard]] inline uint32_t crc32c_inline(const void* data,
                                            size_t len,
                                            uint32_t init = 0) noexcept {
    if (len == 0) [[unlikely]] {
        return init;
    }
#if defined(__SSE4_2__) && (defined(__x86_64__) || defined(_M_X64))
    if (len <= 64) {
        const auto* ptr = static_cast<const uint8_t*>(data);
        uint64_t crc = static_cast<uint64_t>(~init);
        if (len >= 32) {
            uint64_t w0 = 0;
            uint64_t w1 = 0;
            uint64_t w2 = 0;
            uint64_t w3 = 0;
            std::memcpy(&w0, ptr + 0, 8);
            std::memcpy(&w1, ptr + 8, 8);
            std::memcpy(&w2, ptr + 16, 8);
            std::memcpy(&w3, ptr + 24, 8);
            crc = _mm_crc32_u64(crc, w0);
            crc = _mm_crc32_u64(crc, w1);
            crc = _mm_crc32_u64(crc, w2);
            crc = _mm_crc32_u64(crc, w3);
            ptr += 32;
            len -= 32;
            if (len == 0) {
                return static_cast<uint32_t>(~crc);
            }
        }
        if (len >= 32) {
            uint64_t w0 = 0;
            uint64_t w1 = 0;
            uint64_t w2 = 0;
            uint64_t w3 = 0;
            std::memcpy(&w0, ptr + 0, 8);
            std::memcpy(&w1, ptr + 8, 8);
            std::memcpy(&w2, ptr + 16, 8);
            std::memcpy(&w3, ptr + 24, 8);
            crc = _mm_crc32_u64(crc, w0);
            crc = _mm_crc32_u64(crc, w1);
            crc = _mm_crc32_u64(crc, w2);
            crc = _mm_crc32_u64(crc, w3);
            return static_cast<uint32_t>(~crc);
        }
        if (len >= 16) {
            uint64_t w0 = 0;
            uint64_t w1 = 0;
            std::memcpy(&w0, ptr + 0, 8);
            std::memcpy(&w1, ptr + 8, 8);
            crc = _mm_crc32_u64(crc, w0);
            crc = _mm_crc32_u64(crc, w1);
            ptr += 16;
            len -= 16;
        }
        if (len >= 8) {
            uint64_t w0 = 0;
            std::memcpy(&w0, ptr, 8);
            crc = _mm_crc32_u64(crc, w0);
            ptr += 8;
            len -= 8;
        }
        if (len >= 4) {
            uint32_t w0 = 0;
            std::memcpy(&w0, ptr, 4);
            crc = _mm_crc32_u32(static_cast<uint32_t>(crc), w0);
            ptr += 4;
            len -= 4;
        }
        if (len >= 2) {
            uint16_t w0 = 0;
            std::memcpy(&w0, ptr, 2);
            crc = _mm_crc32_u16(static_cast<uint32_t>(crc), w0);
            ptr += 2;
            len -= 2;
        }
        if (len >= 1) {
            crc = _mm_crc32_u8(static_cast<uint32_t>(crc), *ptr);
        }
        return static_cast<uint32_t>(~crc);
    }
#endif
    return crc32c(data, len, init);
}

// Single-pass fused copy + zero-padding [len, padded_len) + CRC32C checksum.
// Requires padded_len >= len and non-overlapping [dst, dst + padded_len) and [src, src + len).
[[nodiscard]] uint32_t copy_and_crc32c_padded(void* dst,
                                              const void* src,
                                              size_t len,
                                              size_t padded_len) noexcept;

}  // namespace chroniclepulse::detail
