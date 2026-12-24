#include "storage/crc32c.hpp"

#include <array>
#include <cstring>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#include <nmmintrin.h>
#include <wmmintrin.h>
#endif

namespace chroniclepulse::detail {

namespace {

constexpr uint32_t kCastagnoliReflectedPoly = 0x82F63B78U;

constexpr std::array<uint32_t, 256> make_crc32c_table() noexcept {
    std::array<uint32_t, 256> table{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t crc = i;
        for (int j = 0; j < 8; ++j) {
            if ((crc & 1U) != 0U) {
                crc = (crc >> 1U) ^ kCastagnoliReflectedPoly;
            } else {
                crc >>= 1U;
            }
        }
        table[i] = crc;
    }
    return table;
}

inline constexpr auto kCrc32cTable = make_crc32c_table();

// Advance reflected CRC-32C state `crc` by `num_bits` zero bits in GF(2)[x] mod P(x).
// Used at compile time to generate exact PCLMULQDQ stream-folding constants:
// For stream chunk length L bytes (>= 8), k_L = step_zero_bits(1U, 8 * L - 64) satisfies:
//   _mm_crc32_u64(0, clmul(crc_a, k_L)) == step_zero_bits(crc_a, 8 * L).
constexpr uint32_t step_zero_bits(uint32_t crc, size_t num_bits) noexcept {
    for (size_t i = 0; i < num_bits; ++i) {
        crc = ((crc & 1U) != 0U) ? ((crc >> 1U) ^ kCastagnoliReflectedPoly) : (crc >> 1U);
    }
    return crc;
}

constexpr uint32_t make_fold_const(size_t chunk_bytes) noexcept {
    return step_zero_bits(1U, chunk_bytes * 8ULL - 64ULL);
}

// Precomputed compile-time folding constants for 3-way parallel SSE4.2+PCLMULQDQ chunks:
//   3 x 1024 B (3072 B), 3 x 256 B (768 B), 3 x 64 B (192 B), plus 2 x 32 B (64 B).
inline constexpr uint32_t kFold2048 = make_fold_const(2048);
inline constexpr uint32_t kFold1024 = make_fold_const(1024);
inline constexpr uint32_t kFold512 = make_fold_const(512);
inline constexpr uint32_t kFold256 = make_fold_const(256);
inline constexpr uint32_t kFold128 = make_fold_const(128);
inline constexpr uint32_t kFold64 = make_fold_const(64);
inline constexpr uint32_t kFold32 = make_fold_const(32);

// Compile-time reflected GF(2) fold constants for 128-bit / 256-bit (V)PCLMULQDQ lanes:
// Folding a 128-bit chunk [lo64, hi64] forward by DistBytes (>= 16):
//   lo64 advances by 8 * DistBytes bits; hi64 advances by 8 * DistBytes - 64 bits.
template <size_t DistBytes>
struct VecFoldConst {
    static_assert(DistBytes >= 16);
    static constexpr int64_t kLo =
        static_cast<int64_t>(step_zero_bits(1U, DistBytes * 8ULL));
    static constexpr int64_t kHi =
        static_cast<int64_t>(step_zero_bits(1U, DistBytes * 8ULL - 64ULL));
};

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))

[[maybe_unused]] __attribute__((target("sse4.2"), always_inline))
inline uint64_t crc32c_u64_8x(uint64_t crc, const uint8_t* ptr) noexcept {
    uint64_t w0 = 0;
    uint64_t w1 = 0;
    uint64_t w2 = 0;
    uint64_t w3 = 0;
    uint64_t w4 = 0;
    uint64_t w5 = 0;
    uint64_t w6 = 0;
    uint64_t w7 = 0;
    std::memcpy(&w0, ptr + 0, 8);
    std::memcpy(&w1, ptr + 8, 8);
    std::memcpy(&w2, ptr + 16, 8);
    std::memcpy(&w3, ptr + 24, 8);
    std::memcpy(&w4, ptr + 32, 8);
    std::memcpy(&w5, ptr + 40, 8);
    std::memcpy(&w6, ptr + 48, 8);
    std::memcpy(&w7, ptr + 56, 8);
    crc = _mm_crc32_u64(crc, w0);
    crc = _mm_crc32_u64(crc, w1);
    crc = _mm_crc32_u64(crc, w2);
    crc = _mm_crc32_u64(crc, w3);
    crc = _mm_crc32_u64(crc, w4);
    crc = _mm_crc32_u64(crc, w5);
    crc = _mm_crc32_u64(crc, w6);
    crc = _mm_crc32_u64(crc, w7);
    return crc;
}

[[maybe_unused]] __attribute__((target("sse4.2"), always_inline))
inline uint64_t crc32c_tail_sse42(uint64_t crc, const uint8_t* ptr, size_t len) noexcept {
    while (len >= 8) {
        uint64_t chunk = 0;
        std::memcpy(&chunk, ptr, sizeof(chunk));
        crc = _mm_crc32_u64(crc, chunk);
        ptr += 8;
        len -= 8;
    }
    if (len >= 4) {
        uint32_t chunk = 0;
        std::memcpy(&chunk, ptr, sizeof(chunk));
        crc = _mm_crc32_u32(static_cast<uint32_t>(crc), chunk);
        ptr += 4;
        len -= 4;
    }
    if (len >= 2) {
        uint16_t chunk = 0;
        std::memcpy(&chunk, ptr, sizeof(chunk));
        crc = _mm_crc32_u16(static_cast<uint32_t>(crc), chunk);
        ptr += 2;
        len -= 2;
    }
    if (len >= 1) {
        crc = _mm_crc32_u8(static_cast<uint32_t>(crc), *ptr);
    }
    return crc;
}

[[maybe_unused]] __attribute__((target("sse4.2")))
uint32_t crc32c_sse42_serial(const void* data, size_t len, uint32_t init) noexcept {
    const auto* ptr = static_cast<const uint8_t*>(data);
    uint64_t crc = static_cast<uint64_t>(~init);

    while (len >= 64) {
        crc = crc32c_u64_8x(crc, ptr);
        ptr += 64;
        len -= 64;
    }
    crc = crc32c_tail_sse42(crc, ptr, len);
    return static_cast<uint32_t>(~crc);
}

// 3-way parallel braided SSE4.2 + PCLMULQDQ CRC-32C (fallback when AVX2+VPCLMULQDQ absent):
template <size_t kStripeBytes, uint32_t kFold2X, uint32_t kFold1X>
[[maybe_unused]] __attribute__((target("sse4.2,pclmul"), always_inline))
inline uint64_t crc32c_braid_3way(uint64_t crc0, const uint8_t* ptr) noexcept {
    static_assert((kStripeBytes % 8) == 0 && kStripeBytes >= 64);
    constexpr size_t kWords = kStripeBytes / 8;

    uint64_t crc1 = 0;
    uint64_t crc2 = 0;
    const uint8_t* p0 = ptr;
    const uint8_t* p1 = ptr + kStripeBytes;
    const uint8_t* p2 = ptr + 2 * kStripeBytes;

    for (size_t i = 0; i < kWords; ++i) {
        uint64_t w0 = 0;
        uint64_t w1 = 0;
        uint64_t w2 = 0;
        std::memcpy(&w0, p0 + i * 8, 8);
        std::memcpy(&w1, p1 + i * 8, 8);
        std::memcpy(&w2, p2 + i * 8, 8);
        crc0 = _mm_crc32_u64(crc0, w0);
        crc1 = _mm_crc32_u64(crc1, w1);
        crc2 = _mm_crc32_u64(crc2, w2);
    }

    const __m128i prod0 = _mm_clmulepi64_si128(
        _mm_cvtsi32_si128(static_cast<int>(static_cast<uint32_t>(crc0))),
        _mm_cvtsi32_si128(static_cast<int>(kFold2X)), 0x00);
    const __m128i prod1 = _mm_clmulepi64_si128(
        _mm_cvtsi32_si128(static_cast<int>(static_cast<uint32_t>(crc1))),
        _mm_cvtsi32_si128(static_cast<int>(kFold1X)), 0x00);
    const uint64_t combined =
        static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_xor_si128(prod0, prod1)));
    return _mm_crc32_u64(0ULL, combined) ^ crc2;
}

[[maybe_unused]] __attribute__((target("sse4.2,pclmul")))
uint32_t crc32c_sse42_pclmul(const void* data, size_t len, uint32_t init) noexcept {
    const auto* ptr = static_cast<const uint8_t*>(data);
    uint64_t crc = static_cast<uint64_t>(~init);

    while (len >= 3072) {
        crc = crc32c_braid_3way<1024, kFold2048, kFold1024>(crc, ptr);
        ptr += 3072;
        len -= 3072;
    }

    while (len >= 768) {
        crc = crc32c_braid_3way<256, kFold512, kFold256>(crc, ptr);
        ptr += 768;
        len -= 768;
    }

    while (len >= 192) {
        crc = crc32c_braid_3way<64, kFold128, kFold64>(crc, ptr);
        ptr += 192;
        len -= 192;
    }

    while (len >= 64) {
        crc = crc32c_u64_8x(crc, ptr);
        ptr += 64;
        len -= 64;
    }

    crc = crc32c_tail_sse42(crc, ptr, len);
    return static_cast<uint32_t>(~crc);
}

template <size_t DistBytes>
__attribute__((target("sse4.2,pclmul,avx2,vpclmulqdq"), always_inline))
inline __m256i fold_const_v256() noexcept {
    return _mm256_set_epi64x(VecFoldConst<DistBytes>::kHi, VecFoldConst<DistBytes>::kLo,
                             VecFoldConst<DistBytes>::kHi, VecFoldConst<DistBytes>::kLo);
}

template <size_t DistBytes>
__attribute__((target("sse4.2,pclmul,avx2,vpclmulqdq"), always_inline))
inline __m128i fold_const_v128() noexcept {
    return _mm_set_epi64x(VecFoldConst<DistBytes>::kHi, VecFoldConst<DistBytes>::kLo);
}

__attribute__((target("sse4.2,pclmul,avx2,vpclmulqdq"), always_inline))
inline __m256i fold_ymm(__m256i v, __m256i k, __m256i next) noexcept {
    const __m256i t0 = _mm256_clmulepi64_epi128(v, k, 0x00);
    const __m256i t1 = _mm256_clmulepi64_epi128(v, k, 0x11);
    return _mm256_xor_si256(next, _mm256_xor_si256(t0, t1));
}

__attribute__((target("sse4.2,pclmul,avx2,vpclmulqdq"), always_inline))
inline __m128i fold_xmm(__m128i v, __m128i k, __m128i next) noexcept {
    const __m128i t0 = _mm_clmulepi64_si128(v, k, 0x00);
    const __m128i t1 = _mm_clmulepi64_si128(v, k, 0x11);
    return _mm_xor_si128(next, _mm_xor_si128(t0, t1));
}

// AVX2 + VPCLMULQDQ 256-bit CRC-32C:
// - >= 256 B: single contiguous stream 8x YMM (256 B/iter) -> fold 8->4->2->1 YMM -> 1 XMM
// - 128..255 B: 4x YMM -> fold 4->2->1 YMM -> 1 XMM
// - 64..127 B: 2x YMM -> fold 2->1 YMM -> 1 XMM
// - Final 128-bit XMM remainder reduces in 2 scalar `crc32q` instructions (Barrett-free!).
// Executes on Port 5 (VPCLMULQDQ), leaving Port 1 (`crc32q`) free for inline RecordHeader CRC.
__attribute__((target("sse4.2,pclmul,avx2,vpclmulqdq")))
uint32_t crc32c_avx2_vpclmul(const void* data, size_t len, uint32_t init) noexcept {
    const auto* ptr = static_cast<const uint8_t*>(data);
    uint64_t crc = static_cast<uint64_t>(~init);

    if (len >= 256) {
        const __m256i k256 = fold_const_v256<256>();
        __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 0));
        __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 32));
        __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 64));
        __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 96));
        __m256i v4 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 128));
        __m256i v5 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 160));
        __m256i v6 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 192));
        __m256i v7 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 224));
        v0 = _mm256_xor_si256(
            v0, _mm256_castsi128_si256(
                    _mm_cvtsi32_si128(static_cast<int>(static_cast<uint32_t>(crc)))));
        ptr += 256;
        len -= 256;

        while (len >= 256) {
            v0 = fold_ymm(v0, k256, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 0)));
            v1 = fold_ymm(v1, k256, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 32)));
            v2 = fold_ymm(v2, k256, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 64)));
            v3 = fold_ymm(v3, k256, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 96)));
            v4 = fold_ymm(v4, k256, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 128)));
            v5 = fold_ymm(v5, k256, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 160)));
            v6 = fold_ymm(v6, k256, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 192)));
            v7 = fold_ymm(v7, k256, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 224)));
            ptr += 256;
            len -= 256;
        }

        const __m256i k128 = fold_const_v256<128>();
        v4 = fold_ymm(v0, k128, v4);
        v5 = fold_ymm(v1, k128, v5);
        v6 = fold_ymm(v2, k128, v6);
        v7 = fold_ymm(v3, k128, v7);

        const __m256i k64 = fold_const_v256<64>();
        v6 = fold_ymm(v4, k64, v6);
        v7 = fold_ymm(v5, k64, v7);

        const __m256i k32 = fold_const_v256<32>();
        v7 = fold_ymm(v6, k32, v7);

        while (len >= 32) {
            v7 = fold_ymm(v7, k32, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr)));
            ptr += 32;
            len -= 32;
        }

        const __m128i k16 = fold_const_v128<16>();
        __m128i rem =
            fold_xmm(_mm256_castsi256_si128(v7), k16, _mm256_extracti128_si256(v7, 1));
        if (len >= 16) {
            rem = fold_xmm(rem, k16, _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr)));
            ptr += 16;
            len -= 16;
        }
        crc = _mm_crc32_u64(0ULL, static_cast<uint64_t>(_mm_cvtsi128_si64(rem)));
        crc = _mm_crc32_u64(crc, static_cast<uint64_t>(_mm_extract_epi64(rem, 1)));
    } else if (len >= 128) {
        __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 0));
        __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 32));
        __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 64));
        __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 96));
        v0 = _mm256_xor_si256(
            v0, _mm256_castsi128_si256(
                    _mm_cvtsi32_si128(static_cast<int>(static_cast<uint32_t>(crc)))));
        ptr += 128;
        len -= 128;

        const __m256i k64 = fold_const_v256<64>();
        v2 = fold_ymm(v0, k64, v2);
        v3 = fold_ymm(v1, k64, v3);

        const __m256i k32 = fold_const_v256<32>();
        v3 = fold_ymm(v2, k32, v3);
        while (len >= 32) {
            v3 = fold_ymm(v3, k32, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr)));
            ptr += 32;
            len -= 32;
        }

        const __m128i k16 = fold_const_v128<16>();
        __m128i rem =
            fold_xmm(_mm256_castsi256_si128(v3), k16, _mm256_extracti128_si256(v3, 1));
        if (len >= 16) {
            rem = fold_xmm(rem, k16, _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr)));
            ptr += 16;
            len -= 16;
        }
        crc = _mm_crc32_u64(0ULL, static_cast<uint64_t>(_mm_cvtsi128_si64(rem)));
        crc = _mm_crc32_u64(crc, static_cast<uint64_t>(_mm_extract_epi64(rem, 1)));
    } else if (len >= 64) {
        __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 0));
        __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 32));
        v0 = _mm256_xor_si256(
            v0, _mm256_castsi128_si256(
                    _mm_cvtsi32_si128(static_cast<int>(static_cast<uint32_t>(crc)))));
        ptr += 64;
        len -= 64;

        const __m256i k32 = fold_const_v256<32>();
        v1 = fold_ymm(v0, k32, v1);
        if (len >= 32) {
            v1 = fold_ymm(v1, k32, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr)));
            ptr += 32;
            len -= 32;
        }

        const __m128i k16 = fold_const_v128<16>();
        __m128i rem =
            fold_xmm(_mm256_castsi256_si128(v1), k16, _mm256_extracti128_si256(v1, 1));
        if (len >= 16) {
            rem = fold_xmm(rem, k16, _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr)));
            ptr += 16;
            len -= 16;
        }
        crc = _mm_crc32_u64(0ULL, static_cast<uint64_t>(_mm_cvtsi128_si64(rem)));
        crc = _mm_crc32_u64(crc, static_cast<uint64_t>(_mm_extract_epi64(rem, 1)));
    }

    crc = crc32c_tail_sse42(crc, ptr, len);
    return static_cast<uint32_t>(~crc);
}

// Single-pass fused copy + zero-padding [len, padded_len) + AVX2+VPCLMULQDQ CRC-32C.
// Reads each source cache line ONCE, storing via normal cacheable `vmovdqu` (optimal for hot
// readers; avoids `vmovntdq` + `sfence` penalties on < 4 KiB and multi-consumer L3 reads).
__attribute__((target("sse4.2,pclmul,avx2,vpclmulqdq")))
uint32_t copy_and_crc32c_padded_vpclmul(void* __restrict dst,
                                        const void* __restrict src,
                                        size_t len,
                                        size_t padded_len) noexcept {
    auto* d = static_cast<uint8_t*>(dst);
    if (len == 0) {
        if (padded_len > 0) {
            std::memset(d, 0, padded_len);
        }
        return 0U;
    }

    if (padded_len > len) {
        const size_t pad_bytes = padded_len - len;
        if (padded_len >= sizeof(uint64_t) && pad_bytes < sizeof(uint64_t)) {
            const uint64_t zero64 = 0ULL;
            std::memcpy(d + padded_len - sizeof(uint64_t), &zero64, sizeof(uint64_t));
        } else {
            std::memset(d + len, 0, pad_bytes);
        }
    }

    const auto* s = static_cast<const uint8_t*>(src);
    uint64_t crc = 0xFFFFFFFFULL;

    if (len >= 256) {
        const __m256i k256 = fold_const_v256<256>();
        __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 0));
        __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 32));
        __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 64));
        __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 96));
        __m256i v4 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 128));
        __m256i v5 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 160));
        __m256i v6 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 192));
        __m256i v7 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 224));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 0), v0);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 32), v1);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 64), v2);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 96), v3);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 128), v4);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 160), v5);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 192), v6);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 224), v7);
        v0 = _mm256_xor_si256(
            v0, _mm256_castsi128_si256(
                    _mm_cvtsi32_si128(static_cast<int>(static_cast<uint32_t>(crc)))));
        s += 256;
        d += 256;
        len -= 256;

        while (len >= 256) {
            const __m256i n0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 0));
            const __m256i n1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 32));
            const __m256i n2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 64));
            const __m256i n3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 96));
            const __m256i n4 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 128));
            const __m256i n5 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 160));
            const __m256i n6 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 192));
            const __m256i n7 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 224));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 0), n0);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 32), n1);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 64), n2);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 96), n3);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 128), n4);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 160), n5);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 192), n6);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 224), n7);
            v0 = fold_ymm(v0, k256, n0);
            v1 = fold_ymm(v1, k256, n1);
            v2 = fold_ymm(v2, k256, n2);
            v3 = fold_ymm(v3, k256, n3);
            v4 = fold_ymm(v4, k256, n4);
            v5 = fold_ymm(v5, k256, n5);
            v6 = fold_ymm(v6, k256, n6);
            v7 = fold_ymm(v7, k256, n7);
            s += 256;
            d += 256;
            len -= 256;
        }

        const __m256i k128 = fold_const_v256<128>();
        v4 = fold_ymm(v0, k128, v4);
        v5 = fold_ymm(v1, k128, v5);
        v6 = fold_ymm(v2, k128, v6);
        v7 = fold_ymm(v3, k128, v7);

        const __m256i k64 = fold_const_v256<64>();
        v6 = fold_ymm(v4, k64, v6);
        v7 = fold_ymm(v5, k64, v7);

        const __m256i k32 = fold_const_v256<32>();
        v7 = fold_ymm(v6, k32, v7);

        while (len >= 32) {
            const __m256i n = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d), n);
            v7 = fold_ymm(v7, k32, n);
            s += 32;
            d += 32;
            len -= 32;
        }

        const __m128i k16 = fold_const_v128<16>();
        __m128i rem =
            fold_xmm(_mm256_castsi256_si128(v7), k16, _mm256_extracti128_si256(v7, 1));
        if (len >= 16) {
            const __m128i n = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(d), n);
            rem = fold_xmm(rem, k16, n);
            s += 16;
            d += 16;
            len -= 16;
        }
        crc = _mm_crc32_u64(0ULL, static_cast<uint64_t>(_mm_cvtsi128_si64(rem)));
        crc = _mm_crc32_u64(crc, static_cast<uint64_t>(_mm_extract_epi64(rem, 1)));
    } else if (len >= 128) {
        __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 0));
        __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 32));
        __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 64));
        __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 96));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 0), v0);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 32), v1);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 64), v2);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 96), v3);
        v0 = _mm256_xor_si256(
            v0, _mm256_castsi128_si256(
                    _mm_cvtsi32_si128(static_cast<int>(static_cast<uint32_t>(crc)))));
        s += 128;
        d += 128;
        len -= 128;

        const __m256i k64 = fold_const_v256<64>();
        v2 = fold_ymm(v0, k64, v2);
        v3 = fold_ymm(v1, k64, v3);

        const __m256i k32 = fold_const_v256<32>();
        v3 = fold_ymm(v2, k32, v3);
        while (len >= 32) {
            const __m256i n = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d), n);
            v3 = fold_ymm(v3, k32, n);
            s += 32;
            d += 32;
            len -= 32;
        }

        const __m128i k16 = fold_const_v128<16>();
        __m128i rem =
            fold_xmm(_mm256_castsi256_si128(v3), k16, _mm256_extracti128_si256(v3, 1));
        if (len >= 16) {
            const __m128i n = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(d), n);
            rem = fold_xmm(rem, k16, n);
            s += 16;
            d += 16;
            len -= 16;
        }
        crc = _mm_crc32_u64(0ULL, static_cast<uint64_t>(_mm_cvtsi128_si64(rem)));
        crc = _mm_crc32_u64(crc, static_cast<uint64_t>(_mm_extract_epi64(rem, 1)));
    } else if (len >= 64) {
        // Fused 64 B: single load -> store + 2-way 32 B parallel crc32q + 1 clmul fold.
        uint64_t w0 = 0;
        uint64_t w1 = 0;
        uint64_t w2 = 0;
        uint64_t w3 = 0;
        uint64_t w4 = 0;
        uint64_t w5 = 0;
        uint64_t w6 = 0;
        uint64_t w7 = 0;
        std::memcpy(&w0, s + 0, 8);
        std::memcpy(&w1, s + 8, 8);
        std::memcpy(&w2, s + 16, 8);
        std::memcpy(&w3, s + 24, 8);
        std::memcpy(&w4, s + 32, 8);
        std::memcpy(&w5, s + 40, 8);
        std::memcpy(&w6, s + 48, 8);
        std::memcpy(&w7, s + 56, 8);
        std::memcpy(d + 0, &w0, 8);
        std::memcpy(d + 8, &w1, 8);
        std::memcpy(d + 16, &w2, 8);
        std::memcpy(d + 24, &w3, 8);
        std::memcpy(d + 32, &w4, 8);
        std::memcpy(d + 40, &w5, 8);
        std::memcpy(d + 48, &w6, 8);
        std::memcpy(d + 56, &w7, 8);
        uint64_t c0 = crc;
        uint64_t c1 = 0;
        c0 = _mm_crc32_u64(c0, w0);
        c1 = _mm_crc32_u64(c1, w4);
        c0 = _mm_crc32_u64(c0, w1);
        c1 = _mm_crc32_u64(c1, w5);
        c0 = _mm_crc32_u64(c0, w2);
        c1 = _mm_crc32_u64(c1, w6);
        c0 = _mm_crc32_u64(c0, w3);
        c1 = _mm_crc32_u64(c1, w7);
        const __m128i prod = _mm_clmulepi64_si128(
            _mm_cvtsi32_si128(static_cast<int>(static_cast<uint32_t>(c0))),
            _mm_cvtsi32_si128(static_cast<int>(kFold32)), 0x00);
        crc = _mm_crc32_u64(0ULL, static_cast<uint64_t>(_mm_cvtsi128_si64(prod))) ^ c1;
        s += 64;
        d += 64;
        len -= 64;
    }

    while (len >= 8) {
        uint64_t w = 0;
        std::memcpy(&w, s, 8);
        std::memcpy(d, &w, 8);
        crc = _mm_crc32_u64(crc, w);
        s += 8;
        d += 8;
        len -= 8;
    }
    if (len >= 4) {
        uint32_t w = 0;
        std::memcpy(&w, s, 4);
        std::memcpy(d, &w, 4);
        crc = _mm_crc32_u32(static_cast<uint32_t>(crc), w);
        s += 4;
        d += 4;
        len -= 4;
    }
    if (len >= 2) {
        uint16_t w = 0;
        std::memcpy(&w, s, 2);
        std::memcpy(d, &w, 2);
        crc = _mm_crc32_u16(static_cast<uint32_t>(crc), w);
        s += 2;
        d += 2;
        len -= 2;
    }
    if (len >= 1) {
        const uint8_t b = *s;
        *d = b;
        crc = _mm_crc32_u8(static_cast<uint32_t>(crc), b);
    }
    return static_cast<uint32_t>(~crc);
}

__attribute__((target("sse4.2")))
uint32_t crc32c_header_sse42(uint64_t state_word,
                             uint64_t sequence,
                             uint32_t payload_crc,
                             uint64_t aux) noexcept {
    uint64_t crc = 0xFFFFFFFFULL;
    crc = _mm_crc32_u64(crc, state_word);
    crc = _mm_crc32_u64(crc, sequence);
    crc = _mm_crc32_u32(static_cast<uint32_t>(crc), payload_crc);
    crc = _mm_crc32_u64(crc, aux);
    return static_cast<uint32_t>(~crc);
}

#endif

[[maybe_unused]]
uint32_t copy_and_crc32c_padded_fallback(void* dst,
                                         const void* src,
                                         size_t len,
                                         size_t padded_len) noexcept {
    auto* d = static_cast<uint8_t*>(dst);
    if (len == 0) {
        if (padded_len > 0) {
            std::memset(d, 0, padded_len);
        }
        return 0U;
    }
    if (padded_len > len) {
        const size_t pad_bytes = padded_len - len;
        if (padded_len >= sizeof(uint64_t) && pad_bytes < sizeof(uint64_t)) {
            const uint64_t zero64 = 0ULL;
            std::memcpy(d + padded_len - sizeof(uint64_t), &zero64, sizeof(uint64_t));
        } else {
            std::memset(d + len, 0, pad_bytes);
        }
    }
    std::memcpy(d, src, len);
    return crc32c(src, len, 0U);
}

struct CpuCrcCaps {
    bool sse42 = false;
    bool pclmul = false;
    bool vpclmul = false;
};

CpuCrcCaps detect_crc_caps() noexcept {
    CpuCrcCaps caps{};
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    __builtin_cpu_init();
    caps.sse42 = (__builtin_cpu_supports("sse4.2") != 0);
    caps.pclmul = caps.sse42 && (__builtin_cpu_supports("pclmul") != 0);
    caps.vpclmul = caps.pclmul &&
                   (__builtin_cpu_supports("avx2") != 0) &&
                   (__builtin_cpu_supports("vpclmulqdq") != 0);
#endif
    return caps;
}

[[maybe_unused]] const CpuCrcCaps g_crc_caps = detect_crc_caps();

}  // namespace

bool crc32c_has_hardware_support() noexcept {
    return detect_crc_caps().sse42;
}

bool crc32c_has_pclmul_support() noexcept {
    return detect_crc_caps().pclmul;
}

bool crc32c_has_vpclmul_support() noexcept {
    return detect_crc_caps().vpclmul;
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
#if defined(__SSE4_2__) && defined(__AVX2__) && defined(__VPCLMULQDQ__)
    return crc32c_avx2_vpclmul(data, len, init);
#elif defined(__SSE4_2__) && defined(__PCLMUL__)
    if (g_crc_caps.vpclmul) [[likely]] {
        return crc32c_avx2_vpclmul(data, len, init);
    }
    return crc32c_sse42_pclmul(data, len, init);
#elif defined(__SSE4_2__)
    if (g_crc_caps.vpclmul) [[likely]] {
        return crc32c_avx2_vpclmul(data, len, init);
    }
    if (g_crc_caps.pclmul) {
        return crc32c_sse42_pclmul(data, len, init);
    }
    return crc32c_sse42_serial(data, len, init);
#else
    if (g_crc_caps.vpclmul) [[likely]] {
        return crc32c_avx2_vpclmul(data, len, init);
    }
    if (g_crc_caps.pclmul) {
        return crc32c_sse42_pclmul(data, len, init);
    }
    if (g_crc_caps.sse42) {
        return crc32c_sse42_serial(data, len, init);
    }
#endif
#endif
    return crc32c_software(data, len, init);
}

uint32_t copy_and_crc32c_padded(void* dst,
                                const void* src,
                                size_t len,
                                size_t padded_len) noexcept {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#if defined(__SSE4_2__) && defined(__AVX2__) && defined(__VPCLMULQDQ__)
    return copy_and_crc32c_padded_vpclmul(dst, src, len, padded_len);
#else
    if (g_crc_caps.vpclmul) [[likely]] {
        return copy_and_crc32c_padded_vpclmul(dst, src, len, padded_len);
    }
#endif
#endif
    return copy_and_crc32c_padded_fallback(dst, src, len, padded_len);
}

uint32_t crc32c_record_header_slow(uint64_t state_word,
                                   uint64_t sequence,
                                   uint32_t payload_crc,
                                   uint64_t aux) noexcept {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    if (g_crc_caps.sse42) [[likely]] {
        return crc32c_header_sse42(state_word, sequence, payload_crc, aux);
    }
#endif
    uint8_t buf[28];
    std::memcpy(buf + 0, &state_word, 8);
    std::memcpy(buf + 8, &sequence, 8);
    std::memcpy(buf + 16, &payload_crc, 4);
    std::memcpy(buf + 20, &aux, 8);
    return crc32c_software(buf, sizeof(buf));
}

}  // namespace chroniclepulse::detail
