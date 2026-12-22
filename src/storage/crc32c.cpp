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

// Precomputed compile-time folding constants for 3-way parallel chunks:
//   3 x 1024 B (3072 B), 3 x 256 B (768 B), 3 x 64 B (192 B).
inline constexpr uint32_t kFold2048 = make_fold_const(2048);
inline constexpr uint32_t kFold1024 = make_fold_const(1024);
inline constexpr uint32_t kFold512 = make_fold_const(512);
inline constexpr uint32_t kFold256 = make_fold_const(256);
inline constexpr uint32_t kFold128 = make_fold_const(128);
inline constexpr uint32_t kFold64 = make_fold_const(64);

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))

__attribute__((target("sse4.2")))
inline uint64_t crc32c_u64_8x(uint64_t crc, const uint8_t* ptr) noexcept {
    uint64_t w0, w1, w2, w3, w4, w5, w6, w7;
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

[[maybe_unused]] __attribute__((target("sse4.2")))
uint32_t crc32c_sse42_serial(const void* data, size_t len, uint32_t init) noexcept {
    const auto* ptr = static_cast<const uint8_t*>(data);
    uint64_t crc = static_cast<uint64_t>(~init);

    while (len > 0 && (reinterpret_cast<uintptr_t>(ptr) & 7U) != 0U) {
        crc = _mm_crc32_u8(static_cast<uint32_t>(crc), *ptr);
        ++ptr;
        --len;
    }

    while (len >= 64) {
        crc = crc32c_u64_8x(crc, ptr);
        ptr += 64;
        len -= 64;
    }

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

    while (len > 0) {
        crc = _mm_crc32_u8(static_cast<uint32_t>(crc), *ptr);
        ++ptr;
        --len;
    }

    return static_cast<uint32_t>(~crc);
}

// 3-way parallel braided SSE4.2 + PCLMULQDQ CRC-32C (Corsix technique):
// Saturates the 1-per-cycle throughput of `crc32q` despite its 3-cycle latency, then folds
// independent stream accumulators in 2 carry-less multiplications + 1 `crc32q`.
template <size_t kStripeBytes, uint32_t kFold2X, uint32_t kFold1X>
__attribute__((target("sse4.2,pclmul"), always_inline))
inline uint64_t crc32c_braid_3way(uint64_t crc0, const uint8_t* ptr) noexcept {
    static_assert((kStripeBytes % 8) == 0 && kStripeBytes >= 64);
    constexpr size_t kWords = kStripeBytes / 8;

    uint64_t crc1 = 0;
    uint64_t crc2 = 0;
    const uint8_t* p0 = ptr;
    const uint8_t* p1 = ptr + kStripeBytes;
    const uint8_t* p2 = ptr + 2 * kStripeBytes;

    for (size_t i = 0; i < kWords; ++i) {
        uint64_t w0, w1, w2;
        std::memcpy(&w0, p0 + i * 8, 8);
        std::memcpy(&w1, p1 + i * 8, 8);
        std::memcpy(&w2, p2 + i * 8, 8);
        crc0 = _mm_crc32_u64(crc0, w0);
        crc1 = _mm_crc32_u64(crc1, w1);
        crc2 = _mm_crc32_u64(crc2, w2);
    }

    const __m128i prod0 = _mm_clmulepi64_si128(
        _mm_cvtsi64_si128(static_cast<int64_t>(crc0 & 0xFFFFFFFFULL)),
        _mm_cvtsi64_si128(static_cast<int64_t>(kFold2X)), 0x00);
    const __m128i prod1 = _mm_clmulepi64_si128(
        _mm_cvtsi64_si128(static_cast<int64_t>(crc1 & 0xFFFFFFFFULL)),
        _mm_cvtsi64_si128(static_cast<int64_t>(kFold1X)), 0x00);
    const uint64_t combined =
        static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_xor_si128(prod0, prod1)));
    return _mm_crc32_u64(0, combined) ^ crc2;
}

__attribute__((target("sse4.2,pclmul")))
uint32_t crc32c_sse42_pclmul(const void* data, size_t len, uint32_t init) noexcept {
    const auto* ptr = static_cast<const uint8_t*>(data);
    uint64_t crc = static_cast<uint64_t>(~init);

    while (len > 0 && (reinterpret_cast<uintptr_t>(ptr) & 7U) != 0U) {
        crc = _mm_crc32_u8(static_cast<uint32_t>(crc), *ptr);
        ++ptr;
        --len;
    }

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

    while (len > 0) {
        crc = _mm_crc32_u8(static_cast<uint32_t>(crc), *ptr);
        ++ptr;
        --len;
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

struct CpuCrcCaps {
    bool sse42 = false;
    bool pclmul = false;
};

CpuCrcCaps detect_crc_caps() noexcept {
    CpuCrcCaps caps{};
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    __builtin_cpu_init();
    caps.sse42 = (__builtin_cpu_supports("sse4.2") != 0);
    caps.pclmul = caps.sse42 && (__builtin_cpu_supports("pclmul") != 0);
#endif
    return caps;
}

const CpuCrcCaps g_crc_caps = detect_crc_caps();

}  // namespace

bool crc32c_has_hardware_support() noexcept {
    return detect_crc_caps().sse42;
}

bool crc32c_has_pclmul_support() noexcept {
    return detect_crc_caps().pclmul;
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
#if defined(__SSE4_2__) && defined(__PCLMUL__)
    return crc32c_sse42_pclmul(data, len, init);
#elif defined(__SSE4_2__)
    if (g_crc_caps.pclmul) {
        return crc32c_sse42_pclmul(data, len, init);
    }
    return crc32c_sse42_serial(data, len, init);
#else
    if (g_crc_caps.pclmul) [[likely]] {
        return crc32c_sse42_pclmul(data, len, init);
    }
    if (g_crc_caps.sse42) {
        return crc32c_sse42_serial(data, len, init);
    }
#endif
#endif
    return crc32c_software(data, len, init);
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
