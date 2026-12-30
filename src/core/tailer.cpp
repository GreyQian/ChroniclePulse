#include "chroniclepulse/tailer.hpp"
#include "checkpoint/checkpoint_store.hpp"
#include "core/queue_impl.hpp"
#include "storage/crc32c.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <utility>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#if defined(__SSE4_2__)
#include <nmmintrin.h>
#endif
#endif

namespace chroniclepulse {

namespace {

#if defined(__GNUC__) || defined(__clang__)
#define CP_COLD_NOINLINE __attribute__((noinline, cold))
#else
#define CP_COLD_NOINLINE
#endif

CP_COLD_NOINLINE Result<ReadView> make_poll_error(ErrorCode ec, const char* msg) {
    return Status::Error(ec, msg);
}

CP_COLD_NOINLINE Result<size_t> make_drain_error(ErrorCode ec, const char* msg) {
    return Status::Error(ec, msg);
}

CP_COLD_NOINLINE Result<Sequence> make_poll_copy_error(ErrorCode ec, const char* msg) {
    return Status::Error(ec, msg);
}

constexpr uint32_t kCastagnoliReflectedPoly = 0x82F63B78U;

constexpr uint32_t tailer_step_zero_bits(uint32_t crc, size_t num_bits) noexcept {
    for (size_t i = 0; i < num_bits; ++i) {
        crc = ((crc & 1U) != 0U) ? ((crc >> 1U) ^ kCastagnoliReflectedPoly) : (crc >> 1U);
    }
    return crc;
}

template <size_t DistBytes>
struct TailerVecFoldConst {
    static constexpr int64_t kLo =
        static_cast<int64_t>(tailer_step_zero_bits(1U, DistBytes * 8ULL));
    static constexpr int64_t kHi =
        static_cast<int64_t>(tailer_step_zero_bits(1U, DistBytes * 8ULL - 64ULL));
};

[[maybe_unused]] const bool g_tailer_has_vpclmul = detail::crc32c_has_vpclmul_support();

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))

template <size_t DistBytes>
__attribute__((target("sse4.2,pclmul,avx2,vpclmulqdq"), always_inline))
inline __m256i tailer_fold_const_v256() noexcept {
    return _mm256_set_epi64x(TailerVecFoldConst<DistBytes>::kHi, TailerVecFoldConst<DistBytes>::kLo,
                             TailerVecFoldConst<DistBytes>::kHi, TailerVecFoldConst<DistBytes>::kLo);
}

template <size_t DistBytes>
__attribute__((target("sse4.2,pclmul,avx2,vpclmulqdq"), always_inline))
inline __m128i tailer_fold_const_v128() noexcept {
    return _mm_set_epi64x(TailerVecFoldConst<DistBytes>::kHi, TailerVecFoldConst<DistBytes>::kLo);
}

__attribute__((target("sse4.2,pclmul,avx2,vpclmulqdq"), always_inline))
inline __m256i tailer_fold_ymm(__m256i v, __m256i k, __m256i next) noexcept {
    const __m256i t0 = _mm256_clmulepi64_epi128(v, k, 0x00);
    const __m256i t1 = _mm256_clmulepi64_epi128(v, k, 0x11);
    return _mm256_xor_si256(next, _mm256_xor_si256(t0, t1));
}

__attribute__((target("sse4.2,pclmul,avx2,vpclmulqdq"), always_inline))
inline __m128i tailer_fold_xmm(__m128i v, __m128i k, __m128i next) noexcept {
    const __m128i t0 = _mm_clmulepi64_si128(v, k, 0x00);
    const __m128i t1 = _mm_clmulepi64_si128(v, k, 0x11);
    return _mm_xor_si128(next, _mm_xor_si128(t0, t1));
}

// K=4 interleaved 256 B verifier: 4 records x 2 YMM (64 B fold stride = 8 YMM live, 0 spills!)
// executes VPCLMULQDQ on Port 5 overlapped with all 4 header CRCs on Port 1 (saturates 24.5 GiB/s DRAM).
__attribute__((target("sse4.2,pclmul,avx2,vpclmulqdq")))
bool verify_4x_256_vpclmul(const detail::RecordHeader* h0,
                           const detail::RecordHeader* h1,
                           const detail::RecordHeader* h2,
                           const detail::RecordHeader* h3,
                           uint64_t sw0,
                           uint64_t sw1,
                           uint64_t sw2,
                           uint64_t sw3,
                           Sequence exp_seq) noexcept {
    const auto* p0 = reinterpret_cast<const uint8_t*>(h0) + kRecordHeaderSize;
    const auto* p1 = reinterpret_cast<const uint8_t*>(h1) + kRecordHeaderSize;
    const auto* p2 = reinterpret_cast<const uint8_t*>(h2) + kRecordHeaderSize;
    const auto* p3 = reinterpret_cast<const uint8_t*>(h3) + kRecordHeaderSize;

    const __m256i initv = _mm256_castsi128_si256(_mm_cvtsi32_si128(-1));
    const __m256i k64 = tailer_fold_const_v256<64>();
    const __m256i k32 = tailer_fold_const_v256<32>();
    const __m128i k16 = tailer_fold_const_v128<16>();

    __m256i a0 = _mm256_xor_si256(
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p0 + 0)), initv);
    __m256i a1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p0 + 32));
    __m256i b0 = _mm256_xor_si256(
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p1 + 0)), initv);
    __m256i b1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p1 + 32));
    __m256i c0 = _mm256_xor_si256(
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p2 + 0)), initv);
    __m256i c1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p2 + 32));
    __m256i d0 = _mm256_xor_si256(
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p3 + 0)), initv);
    __m256i d1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p3 + 32));

    uint64_t hc0 = _mm_crc32_u64(0xFFFFFFFFULL, sw0);
    uint64_t hc1 = _mm_crc32_u64(0xFFFFFFFFULL, sw1);
    uint64_t hc2 = _mm_crc32_u64(0xFFFFFFFFULL, sw2);
    uint64_t hc3 = _mm_crc32_u64(0xFFFFFFFFULL, sw3);

    a0 = tailer_fold_ymm(a0, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p0 + 64)));
    a1 = tailer_fold_ymm(a1, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p0 + 96)));
    b0 = tailer_fold_ymm(b0, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p1 + 64)));
    b1 = tailer_fold_ymm(b1, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p1 + 96)));
    c0 = tailer_fold_ymm(c0, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p2 + 64)));
    c1 = tailer_fold_ymm(c1, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p2 + 96)));
    d0 = tailer_fold_ymm(d0, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p3 + 64)));
    d1 = tailer_fold_ymm(d1, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p3 + 96)));

    const uint64_t sq0 = h0->sequence;
    const uint64_t sq1 = h1->sequence;
    const uint64_t sq2 = h2->sequence;
    const uint64_t sq3 = h3->sequence;
    hc0 = _mm_crc32_u64(hc0, sq0);
    hc1 = _mm_crc32_u64(hc1, sq1);
    hc2 = _mm_crc32_u64(hc2, sq2);
    hc3 = _mm_crc32_u64(hc3, sq3);

    a0 = tailer_fold_ymm(a0, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p0 + 128)));
    a1 = tailer_fold_ymm(a1, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p0 + 160)));
    b0 = tailer_fold_ymm(b0, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p1 + 128)));
    b1 = tailer_fold_ymm(b1, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p1 + 160)));
    c0 = tailer_fold_ymm(c0, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p2 + 128)));
    c1 = tailer_fold_ymm(c1, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p2 + 160)));
    d0 = tailer_fold_ymm(d0, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p3 + 128)));
    d1 = tailer_fold_ymm(d1, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p3 + 160)));

    const uint32_t pc0 = h0->payload_crc32c;
    const uint32_t pc1 = h1->payload_crc32c;
    const uint32_t pc2 = h2->payload_crc32c;
    const uint32_t pc3 = h3->payload_crc32c;
    hc0 = _mm_crc32_u32(static_cast<uint32_t>(hc0), pc0);
    hc1 = _mm_crc32_u32(static_cast<uint32_t>(hc1), pc1);
    hc2 = _mm_crc32_u32(static_cast<uint32_t>(hc2), pc2);
    hc3 = _mm_crc32_u32(static_cast<uint32_t>(hc3), pc3);

    a0 = tailer_fold_ymm(a0, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p0 + 192)));
    a1 = tailer_fold_ymm(a1, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p0 + 224)));
    b0 = tailer_fold_ymm(b0, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p1 + 192)));
    b1 = tailer_fold_ymm(b1, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p1 + 224)));
    c0 = tailer_fold_ymm(c0, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p2 + 192)));
    c1 = tailer_fold_ymm(c1, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p2 + 224)));
    d0 = tailer_fold_ymm(d0, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p3 + 192)));
    d1 = tailer_fold_ymm(d1, k64, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p3 + 224)));

    const uint64_t ax0 = h0->aux;
    const uint64_t ax1 = h1->aux;
    const uint64_t ax2 = h2->aux;
    const uint64_t ax3 = h3->aux;
    hc0 = _mm_crc32_u64(hc0, ax0);
    hc1 = _mm_crc32_u64(hc1, ax1);
    hc2 = _mm_crc32_u64(hc2, ax2);
    hc3 = _mm_crc32_u64(hc3, ax3);

    a1 = tailer_fold_ymm(a0, k32, a1);
    b1 = tailer_fold_ymm(b0, k32, b1);
    c1 = tailer_fold_ymm(c0, k32, c1);
    d1 = tailer_fold_ymm(d0, k32, d1);

    const __m128i ra =
        tailer_fold_xmm(_mm256_castsi256_si128(a1), k16, _mm256_extracti128_si256(a1, 1));
    const __m128i rb =
        tailer_fold_xmm(_mm256_castsi256_si128(b1), k16, _mm256_extracti128_si256(b1, 1));
    const __m128i rc =
        tailer_fold_xmm(_mm256_castsi256_si128(c1), k16, _mm256_extracti128_si256(c1, 1));
    const __m128i rd =
        tailer_fold_xmm(_mm256_castsi256_si128(d1), k16, _mm256_extracti128_si256(d1, 1));

    uint64_t ca = _mm_crc32_u64(0ULL, static_cast<uint64_t>(_mm_cvtsi128_si64(ra)));
    uint64_t cb = _mm_crc32_u64(0ULL, static_cast<uint64_t>(_mm_cvtsi128_si64(rb)));
    uint64_t cc = _mm_crc32_u64(0ULL, static_cast<uint64_t>(_mm_cvtsi128_si64(rc)));
    uint64_t cd = _mm_crc32_u64(0ULL, static_cast<uint64_t>(_mm_cvtsi128_si64(rd)));
    ca = _mm_crc32_u64(ca, static_cast<uint64_t>(_mm_extract_epi64(ra, 1)));
    cb = _mm_crc32_u64(cb, static_cast<uint64_t>(_mm_extract_epi64(rb, 1)));
    cc = _mm_crc32_u64(cc, static_cast<uint64_t>(_mm_extract_epi64(rc, 1)));
    cd = _mm_crc32_u64(cd, static_cast<uint64_t>(_mm_extract_epi64(rd, 1)));

    const uint64_t bad =
        (sq0 ^ exp_seq) | (sq1 ^ (exp_seq + 1)) | (sq2 ^ (exp_seq + 2)) | (sq3 ^ (exp_seq + 3)) |
        ax0 | ax1 | ax2 | ax3 |
        (static_cast<uint32_t>(~hc0) ^ h0->header_crc32c) |
        (static_cast<uint32_t>(~hc1) ^ h1->header_crc32c) |
        (static_cast<uint32_t>(~hc2) ^ h2->header_crc32c) |
        (static_cast<uint32_t>(~hc3) ^ h3->header_crc32c) |
        (static_cast<uint32_t>(~ca) ^ pc0) | (static_cast<uint32_t>(~cb) ^ pc1) |
        (static_cast<uint32_t>(~cc) ^ pc2) | (static_cast<uint32_t>(~cd) ^ pc3);
    return bad == 0ULL;
}

#endif

#if defined(__SSE4_2__) && (defined(__x86_64__) || defined(_M_X64))

// K=4 interleaved 64 B pure SSE4.2 crc32q verifier (4x Port-1 ILP, zero YMM/vzeroupper overhead).
inline bool verify_4x_64_crc32q(const detail::RecordHeader* h0,
                                const detail::RecordHeader* h1,
                                const detail::RecordHeader* h2,
                                const detail::RecordHeader* h3,
                                uint64_t sw0,
                                uint64_t sw1,
                                uint64_t sw2,
                                uint64_t sw3,
                                Sequence exp_seq) noexcept {
    const auto* p0 = reinterpret_cast<const uint8_t*>(h0) + kRecordHeaderSize;
    const auto* p1 = reinterpret_cast<const uint8_t*>(h1) + kRecordHeaderSize;
    const auto* p2 = reinterpret_cast<const uint8_t*>(h2) + kRecordHeaderSize;
    const auto* p3 = reinterpret_cast<const uint8_t*>(h3) + kRecordHeaderSize;

    const uint64_t sq0 = h0->sequence;
    const uint64_t sq1 = h1->sequence;
    const uint64_t sq2 = h2->sequence;
    const uint64_t sq3 = h3->sequence;
    const uint32_t pc0 = h0->payload_crc32c;
    const uint32_t pc1 = h1->payload_crc32c;
    const uint32_t pc2 = h2->payload_crc32c;
    const uint32_t pc3 = h3->payload_crc32c;
    const uint64_t ax0 = h0->aux;
    const uint64_t ax1 = h1->aux;
    const uint64_t ax2 = h2->aux;
    const uint64_t ax3 = h3->aux;

    uint64_t hc0 = _mm_crc32_u64(0xFFFFFFFFULL, sw0);
    uint64_t hc1 = _mm_crc32_u64(0xFFFFFFFFULL, sw1);
    uint64_t hc2 = _mm_crc32_u64(0xFFFFFFFFULL, sw2);
    uint64_t hc3 = _mm_crc32_u64(0xFFFFFFFFULL, sw3);
    hc0 = _mm_crc32_u64(hc0, sq0);
    hc1 = _mm_crc32_u64(hc1, sq1);
    hc2 = _mm_crc32_u64(hc2, sq2);
    hc3 = _mm_crc32_u64(hc3, sq3);
    hc0 = _mm_crc32_u32(static_cast<uint32_t>(hc0), pc0);
    hc1 = _mm_crc32_u32(static_cast<uint32_t>(hc1), pc1);
    hc2 = _mm_crc32_u32(static_cast<uint32_t>(hc2), pc2);
    hc3 = _mm_crc32_u32(static_cast<uint32_t>(hc3), pc3);
    hc0 = _mm_crc32_u64(hc0, ax0);
    hc1 = _mm_crc32_u64(hc1, ax1);
    hc2 = _mm_crc32_u64(hc2, ax2);
    hc3 = _mm_crc32_u64(hc3, ax3);

    uint64_t c0 = 0xFFFFFFFFULL;
    uint64_t c1 = 0xFFFFFFFFULL;
    uint64_t c2 = 0xFFFFFFFFULL;
    uint64_t c3 = 0xFFFFFFFFULL;
    for (size_t off = 0; off < 64; off += 8) {
        uint64_t w0 = 0;
        uint64_t w1 = 0;
        uint64_t w2 = 0;
        uint64_t w3 = 0;
        std::memcpy(&w0, p0 + off, 8);
        std::memcpy(&w1, p1 + off, 8);
        std::memcpy(&w2, p2 + off, 8);
        std::memcpy(&w3, p3 + off, 8);
        c0 = _mm_crc32_u64(c0, w0);
        c1 = _mm_crc32_u64(c1, w1);
        c2 = _mm_crc32_u64(c2, w2);
        c3 = _mm_crc32_u64(c3, w3);
    }

    const uint64_t bad =
        (sq0 ^ exp_seq) | (sq1 ^ (exp_seq + 1)) | (sq2 ^ (exp_seq + 2)) | (sq3 ^ (exp_seq + 3)) |
        ax0 | ax1 | ax2 | ax3 |
        (static_cast<uint32_t>(~hc0) ^ h0->header_crc32c) |
        (static_cast<uint32_t>(~hc1) ^ h1->header_crc32c) |
        (static_cast<uint32_t>(~hc2) ^ h2->header_crc32c) |
        (static_cast<uint32_t>(~hc3) ^ h3->header_crc32c) |
        (static_cast<uint32_t>(~c0) ^ pc0) | (static_cast<uint32_t>(~c1) ^ pc1) |
        (static_cast<uint32_t>(~c2) ^ pc2) | (static_cast<uint32_t>(~c3) ^ pc3);
    return bad == 0ULL;
}

#endif

// Bounds (offset + kRecordHeaderSize + padded_len + kSealReserveSize <= seg_cap) MUST ALREADY
// be validated before invoking this helper.
// On x86_64 SSE4.2, interleaves the 4-op RecordHeader CRC32C chain with the independent
// small-payload (32..128B) CRC32C chain so both execute concurrently on the 1/cycle (3-cycle lat)
// hardware CRC32 unit, hiding header CRC latency completely.
[[nodiscard]] inline bool verify_header_and_payload_crc_ilp(
    uint64_t word,
    uint64_t seq,
    uint32_t stored_payload_crc,
    uint32_t stored_header_crc,
    uint64_t aux,
    const std::byte* payload_ptr,
    size_t payload_len,
    bool verify_payload) noexcept {
#if defined(__SSE4_2__) && (defined(__x86_64__) || defined(_M_X64))
    if (verify_payload && payload_len == 64) [[likely]] {
        const auto* p = reinterpret_cast<const uint8_t*>(payload_ptr);
        uint64_t v0 = 0, v1 = 0, v2 = 0, v3 = 0;
        uint64_t v4 = 0, v5 = 0, v6 = 0, v7 = 0;
        std::memcpy(&v0, p + 0, 8);
        std::memcpy(&v1, p + 8, 8);
        std::memcpy(&v2, p + 16, 8);
        std::memcpy(&v3, p + 24, 8);
        std::memcpy(&v4, p + 32, 8);
        std::memcpy(&v5, p + 40, 8);
        std::memcpy(&v6, p + 48, 8);
        std::memcpy(&v7, p + 56, 8);

        uint64_t hcrc = 0xFFFFFFFFULL;
        uint64_t pcrc = 0xFFFFFFFFULL;
        hcrc = _mm_crc32_u64(hcrc, word);
        pcrc = _mm_crc32_u64(pcrc, v0);
        hcrc = _mm_crc32_u64(hcrc, seq);
        pcrc = _mm_crc32_u64(pcrc, v1);
        hcrc = _mm_crc32_u32(static_cast<uint32_t>(hcrc), stored_payload_crc);
        pcrc = _mm_crc32_u64(pcrc, v2);
        hcrc = _mm_crc32_u64(hcrc, aux);
        pcrc = _mm_crc32_u64(pcrc, v3);
        pcrc = _mm_crc32_u64(pcrc, v4);
        pcrc = _mm_crc32_u64(pcrc, v5);
        pcrc = _mm_crc32_u64(pcrc, v6);
        pcrc = _mm_crc32_u64(pcrc, v7);

        const uint64_t bad =
            aux | (static_cast<uint32_t>(~hcrc) ^ stored_header_crc) |
            (static_cast<uint32_t>(~pcrc) ^ stored_payload_crc);
        return bad == 0ULL;
    }
    if (verify_payload && payload_len >= 32 && payload_len <= 128) {
        const auto* p = reinterpret_cast<const uint8_t*>(payload_ptr);
        uint64_t v0 = 0, v1 = 0, v2 = 0, v3 = 0;
        std::memcpy(&v0, p + 0, 8);
        std::memcpy(&v1, p + 8, 8);
        std::memcpy(&v2, p + 16, 8);
        std::memcpy(&v3, p + 24, 8);

        uint64_t hcrc = 0xFFFFFFFFULL;
        uint64_t pcrc = 0xFFFFFFFFULL;

        hcrc = _mm_crc32_u64(hcrc, word);
        pcrc = _mm_crc32_u64(pcrc, v0);
        hcrc = _mm_crc32_u64(hcrc, seq);
        pcrc = _mm_crc32_u64(pcrc, v1);
        hcrc = _mm_crc32_u32(static_cast<uint32_t>(hcrc), stored_payload_crc);
        pcrc = _mm_crc32_u64(pcrc, v2);
        hcrc = _mm_crc32_u64(hcrc, aux);
        pcrc = _mm_crc32_u64(pcrc, v3);

        if (aux != 0 || stored_header_crc != static_cast<uint32_t>(~hcrc)) [[unlikely]] {
            return false;
        }

        size_t i = 32;
        for (; i + 8 <= payload_len; i += 8) {
            uint64_t v = 0;
            std::memcpy(&v, p + i, 8);
            pcrc = _mm_crc32_u64(pcrc, v);
        }
        if (i + 4 <= payload_len) {
            uint32_t v = 0;
            std::memcpy(&v, p + i, 4);
            pcrc = _mm_crc32_u32(static_cast<uint32_t>(pcrc), v);
            i += 4;
        }
        if (i + 2 <= payload_len) {
            uint16_t v = 0;
            std::memcpy(&v, p + i, 2);
            pcrc = _mm_crc32_u16(static_cast<uint32_t>(pcrc), v);
            i += 2;
        }
        if (i < payload_len) {
            pcrc = _mm_crc32_u8(static_cast<uint32_t>(pcrc), p[i]);
        }
        return static_cast<uint32_t>(~pcrc) == stored_payload_crc;
    }
#endif
    const uint32_t expected_hcrc =
        detail::compute_record_header_crc(word, seq, stored_payload_crc, aux);
    if (aux != 0 || stored_header_crc != expected_hcrc) [[unlikely]] {
        return false;
    }
    if (verify_payload) {
        const uint32_t actual_crc = detail::crc32c_inline(payload_ptr, payload_len);
        if (actual_crc != stored_payload_crc) [[unlikely]] {
            return false;
        }
    }
    return true;
}

}  // namespace

ReadView::ReadView(ReadView&& other) noexcept
    : segment_pin_(other.segment_pin_),
      tailer_state_(other.tailer_state_),
      sequence_(other.sequence_),
      segment_id_(other.segment_id_),
      next_offset_(other.next_offset_),
      payload_(other.payload_),
      valid_(other.valid_),
      advanced_(other.advanced_) {
    other.segment_pin_ = nullptr;
    other.tailer_state_ = nullptr;
    other.valid_ = false;
    other.advanced_ = true;
    other.payload_ = {};
}

ReadView& ReadView::operator=(ReadView&& other) noexcept {
    if (this != &other) {
        if (valid_ && !advanced_ && tailer_state_ != nullptr) {
            tailer_state_->has_active_view.store(false, std::memory_order_release);
        }
        if (segment_pin_ != nullptr || tailer_state_ != nullptr) {
            const uint64_t tok = detail::current_thread_token();
            if (segment_pin_ != nullptr) {
                segment_pin_->release_borrowed_with_token(tok);
            }
            if (tailer_state_ != nullptr) {
                tailer_state_->release_borrowed_with_token(tok);
            }
        }

        segment_pin_ = other.segment_pin_;
        tailer_state_ = other.tailer_state_;
        sequence_ = other.sequence_;
        segment_id_ = other.segment_id_;
        next_offset_ = other.next_offset_;
        payload_ = other.payload_;
        valid_ = other.valid_;
        advanced_ = other.advanced_;

        other.segment_pin_ = nullptr;
        other.tailer_state_ = nullptr;
        other.valid_ = false;
        other.advanced_ = true;
        other.payload_ = {};
    }
    return *this;
}

void ReadView::destroy_slow() noexcept {
    if (valid_ && !advanced_ && tailer_state_ != nullptr) {
        // Released without advance(): cursor intentionally stays at sequence_ so next poll rereads!
        tailer_state_->has_active_view.store(false, std::memory_order_release);
    }
    const uint64_t tok = detail::current_thread_token();
    if (segment_pin_ != nullptr) [[likely]] {
        segment_pin_->release_borrowed_with_token(tok);
    }
    if (tailer_state_ != nullptr) [[likely]] {
        tailer_state_->release_borrowed_with_token(tok);
    }
}

void ReadView::advance() noexcept {
    if (!valid_ || advanced_) {
        return;
    }
    if (tailer_state_ != nullptr) [[likely]] {
        tailer_state_->current_offset = next_offset_;
        tailer_state_->next_sequence = sequence_ + 1;
        tailer_state_->has_active_view.store(false, std::memory_order_release);
    }
    advanced_ = true;
}

Tailer::Tailer(std::shared_ptr<detail::QueueImpl> queue,
               detail::TailerState* state) noexcept
    : queue_(std::move(queue)), state_(state) {}

Tailer::Tailer(Tailer&& other) noexcept
    : queue_(std::move(other.queue_)), state_(other.state_) {
    if (state_ != nullptr) {
        state_->flush_bias_before_owner_move();
        if (state_->cached_pin != nullptr) {
            state_->cached_pin->flush_bias_before_owner_move();
        }
    }
    other.state_ = nullptr;
}

Tailer& Tailer::operator=(Tailer&& other) noexcept {
    if (this != &other) {
        if (state_ != nullptr) {
            state_->named_lock.unlock();
            state_->metrics_owner = nullptr;
            if (queue_) {
                queue_->metrics().release_reader_stripe(state_->metrics_stripe);
            }
            state_->release_owner();
        }
        queue_ = std::move(other.queue_);
        state_ = other.state_;
        if (state_ != nullptr) {
            state_->flush_bias_before_owner_move();
            if (state_->cached_pin != nullptr) {
                state_->cached_pin->flush_bias_before_owner_move();
            }
        }
        other.state_ = nullptr;
    }
    return *this;
}

Tailer::~Tailer() {
    // Intentionally does NOT auto-checkpoint named subscriptions!
    if (state_ != nullptr) {
        state_->named_lock.unlock();
        // Release metrics stripe while QueueImpl is guaranteed still alive via queue_!
        state_->metrics_owner = nullptr;
        if (queue_) {
            queue_->metrics().release_reader_stripe(state_->metrics_stripe);
        }
        state_->release_owner();
        state_ = nullptr;
    }
}

bool Tailer::valid() const noexcept {
    return queue_ != nullptr && state_ != nullptr;
}

// Cold path split out of Tailer::poll() so the hot path has zero ReadRecordResult 64B stack init,
// zero temporary ReadView + ~ReadView() call, zero vzeroupper, and zero stack canary overhead.
CP_COLD_NOINLINE
static Result<ReadView> poll_slow_path(detail::QueueImpl* queue,
                                       detail::TailerState* state) {
    const bool verify_crc = (queue->config().checksum_mode == ChecksumMode::Crc32c);
    const uint64_t max_len = queue->config().max_message_size;

    while (true) {
        if (!state->cached_segment ||
            state->cached_segment->segment_id() != state->current_segment_id) {
            auto seg_res = queue->get_or_open_segment(state->current_segment_id, false);
            if (!seg_res) {
                return seg_res.status();
            }
            state->reset_cached_pin(seg_res.value());
        } else if (state->cached_pin == nullptr ||
                   state->cached_seg_base == nullptr ||
                   state->cached_pin->segment != state->cached_segment) {
            state->reset_cached_pin(state->cached_segment);
        }

        auto slot = state->cached_segment->inspect_slot(
            state->current_offset, state->next_sequence, max_len, verify_crc);

        if (slot.kind == detail::ReadRecordResult::Kind::Committed) {
            const uint64_t tok = detail::current_thread_token();
            state->cached_pin->acquire_borrowed_with_token(tok);
            state->acquire_borrowed_with_token(tok);
            state->has_active_view.store(true, std::memory_order_relaxed);
            queue->metrics().inc_poll_hits(state->metrics_stripe, slot.payload.size());
            return Result<ReadView>(std::in_place, state->cached_pin, state, slot.sequence,
                                    state->current_segment_id, slot.next_offset, slot.payload);
        }

        if (slot.kind == detail::ReadRecordResult::Kind::NoData) {
            queue->metrics().inc_poll_empty(state->metrics_stripe);
            return Status::Error(ErrorCode::NoData);
        }

        if (slot.kind == detail::ReadRecordResult::Kind::Sealed) {
            auto next_seg = queue->get_or_open_segment(slot.sealed.next_segment_id, false);
            if (!next_seg) {
                return next_seg.status();
            }
            if (next_seg.value()->base_sequence() != slot.sealed.next_base_sequence) [[unlikely]] {
                return Status::Error(ErrorCode::CorruptedData,
                                     "sealed next_base_sequence does not match next segment header");
            }
            state->reset_cached_pin(next_seg.value());
            state->current_segment_id = slot.sealed.next_segment_id;
            state->current_offset = kSegmentHeaderSize;
            continue;
        }

        return slot.to_error_status();
    }
}

Result<ReadView> Tailer::poll() {
    if (!valid()) [[unlikely]] {
        return make_poll_error(ErrorCode::InvalidArgument, "tailer is not valid");
    }
    detail::TailerState* st = state_;
    if (st->has_active_view.load(std::memory_order_acquire)) [[unlikely]] {
        return make_poll_error(ErrorCode::ActiveView,
                               "cannot poll while a previous ReadView is still active");
    }

    // All hot fields live on TailerState CL0 (no SegmentPin CL1 touch on fast path!).
    detail::SegmentPin* const pin = st->cached_pin;
    const uint8_t* const base = st->cached_seg_base;
    const uint64_t seg_cap = st->cached_seg_cap;
    const uint64_t off = st->current_offset;
    if (pin == nullptr || base == nullptr ||
        off + sizeof(detail::RecordHeader) > seg_cap) [[unlikely]] {
        return poll_slow_path(queue_.get(), st);
    }

    const auto* hdr = reinterpret_cast<const detail::RecordHeader*>(base + off);
    const uint64_t word =
        std::atomic_ref<uint64_t>(const_cast<uint64_t&>(hdr->state_word))
            .load(std::memory_order_acquire);
    const uint8_t state_raw = detail::decode_state_raw(word);

    if (state_raw == static_cast<uint8_t>(detail::RecordState::Committed)) [[likely]] {
        const uint8_t flags = detail::decode_flags(word);
        const uint64_t payload_len = detail::decode_payload_length(word);
        const auto& cfg = queue_->config();
        const uint64_t max_len = cfg.max_message_size;

        if ((flags & ~detail::kRecordFlagHasCrc32c) == 0U && payload_len <= max_len) [[likely]] {
            const uint64_t padded_len = (payload_len + (kRecordAlignment - 1ULL)) &
                                        ~(kRecordAlignment - 1ULL);
            const uint64_t total_size = kRecordHeaderSize + padded_len;
            if (total_size <= seg_cap - off &&
                (seg_cap - (off + total_size)) >= kSealReserveSize) [[likely]] {
                const uint64_t rseq = hdr->sequence;
                const uint32_t pcrc = hdr->payload_crc32c;
                const uint32_t hcrc = hdr->header_crc32c;
                const uint64_t aux = hdr->aux;
                const auto* payload_ptr =
                    reinterpret_cast<const std::byte*>(hdr) + kRecordHeaderSize;
                const bool do_payload_crc =
                    (cfg.checksum_mode == ChecksumMode::Crc32c) &&
                    ((flags & detail::kRecordFlagHasCrc32c) != 0U);

                if (rseq == st->next_sequence &&
                    verify_header_and_payload_crc_ilp(
                        word, rseq, pcrc, hcrc, aux, payload_ptr,
                        static_cast<size_t>(payload_len), do_payload_crc)) [[likely]] {
                    const uint64_t tok = detail::current_thread_token();
                    pin->acquire_borrowed_with_token(tok);
                    st->acquire_borrowed_with_token(tok);
                    st->has_active_view.store(true, std::memory_order_relaxed);
                    queue_->metrics().inc_poll_hits(st->metrics_stripe, payload_len);
                    // In-place construction inside Result<ReadView>: ZERO stack temp & ZERO ~ReadView()!
                    return Result<ReadView>(std::in_place, pin, st, rseq, st->current_segment_id,
                                            off + total_size,
                                            ByteSpan(payload_ptr, static_cast<size_t>(payload_len)));
                }
            }
        }
        return poll_slow_path(queue_.get(), st);
    }

    if (state_raw <= static_cast<uint8_t>(detail::RecordState::Writing)) [[likely]] {
        queue_->metrics().inc_poll_empty(st->metrics_stripe);
        return Status::Error(ErrorCode::NoData);
    }

    return poll_slow_path(queue_.get(), st);
}

CP_COLD_NOINLINE
static Result<size_t> drain_roll_segment_slow(detail::QueueImpl* queue,
                                              detail::TailerState* st,
                                              detail::Segment*& seg,
                                              const uint8_t*& base,
                                              uint64_t& seg_cap,
                                              SegmentId& cur_seg_id,
                                              uint64_t& off,
                                              Sequence seq,
                                              uint64_t max_len,
                                              size_t already_drained) {
    auto slot = seg->inspect_slot(off, seq, max_len, false);
    if (slot.kind != detail::ReadRecordResult::Kind::Sealed) [[unlikely]] {
        if (already_drained > 0) {
            return already_drained;
        }
        return slot.to_error_status();
    }
    auto next_seg = queue->get_or_open_segment(slot.sealed.next_segment_id, false);
    if (!next_seg) {
        if (already_drained > 0) {
            return already_drained;
        }
        return next_seg.status();
    }
    if (next_seg.value()->base_sequence() != slot.sealed.next_base_sequence) [[unlikely]] {
        if (already_drained > 0) {
            return already_drained;
        }
        return Status::Error(
            ErrorCode::CorruptedData,
            "sealed next_base_sequence does not match next segment header");
    }
    st->reset_cached_pin(next_seg.value());
    seg = st->cached_segment.get();
    base = st->cached_seg_base;
    seg_cap = st->cached_seg_cap;
    cur_seg_id = slot.sealed.next_segment_id;
    off = kSegmentHeaderSize;
    return size_t{0};  // 0 sentinel = rolled successfully, keep draining
}

CP_COLD_NOINLINE
static Result<size_t> drain_error_slow(detail::Segment* seg,
                                       uint64_t off,
                                       Sequence seq,
                                       uint64_t max_len,
                                       bool verify_crc,
                                       size_t already_drained) {
    if (already_drained > 0) {
        return already_drained;
    }
    return seg->inspect_slot(off, seq, max_len, verify_crc).to_error_status();
}

Result<size_t> Tailer::drain_impl(
    bool (*batch_cb)(void*, SegmentId, const detail::DrainBatchItem*, size_t, size_t*),
    void* ctx,
    size_t max_records) {
    if (!valid()) [[unlikely]] {
        return make_drain_error(ErrorCode::InvalidArgument, "tailer is not valid");
    }
    detail::TailerState* st = state_;
    if (st->has_active_view.load(std::memory_order_acquire)) [[unlikely]] {
        return make_drain_error(ErrorCode::ActiveView,
                                "cannot drain while a previous ReadView is still active");
    }
    if (max_records == 0) [[unlikely]] {
        return size_t{0};
    }

    const auto& cfg = queue_->config();
    const bool verify_crc = (cfg.checksum_mode == ChecksumMode::Crc32c);
    const uint64_t max_len = cfg.max_message_size;

    if (!st->cached_segment ||
        st->cached_segment->segment_id() != st->current_segment_id ||
        st->cached_seg_base == nullptr) [[unlikely]] {
        if (!st->cached_segment || st->cached_segment->segment_id() != st->current_segment_id) {
            auto seg_res = queue_->get_or_open_segment(st->current_segment_id, false);
            if (!seg_res) {
                return seg_res.status();
            }
            st->reset_cached_pin(seg_res.value());
        } else {
            st->reset_cached_pin(st->cached_segment);
        }
    }

    detail::Segment* seg = st->cached_segment.get();
    const uint8_t* base = st->cached_seg_base;
    uint64_t seg_cap = st->cached_seg_cap;
    if (base == nullptr || seg_cap < kSegmentHeaderSize + sizeof(detail::RecordHeader)) [[unlikely]] {
        return make_drain_error(ErrorCode::CorruptedData, "invalid segment mapping");
    }

    // Fast NoData early-return BEFORE DrainGuard setup/teardown on caught-up live tails:
    // avoids has_active_view acquire/release stores and cursor writebacks on empty spins.
    const uint64_t init_off = st->current_offset;
    uint64_t init_word = 0;
    bool has_init_word = false;
    if (init_off >= kSegmentHeaderSize && (init_off & (kRecordAlignment - 1ULL)) == 0 &&
        init_off + sizeof(detail::RecordHeader) <= seg_cap) [[likely]] {
        const auto* h0 = reinterpret_cast<const detail::RecordHeader*>(base + init_off);
        init_word = std::atomic_ref<uint64_t>(const_cast<uint64_t&>(h0->state_word))
                        .load(std::memory_order_acquire);
        if (detail::decode_state_raw(init_word) <= static_cast<uint8_t>(detail::RecordState::Writing)) {
            queue_->metrics().inc_poll_empty(st->metrics_stripe);
            return size_t{0};
        }
        has_init_word = true;
    }

    constexpr size_t kMiniBatch = 16;
    std::array<detail::DrainBatchItem, kMiniBatch> batch;
    std::array<uint64_t, kMiniBatch> batch_next_offs;
    std::array<uint64_t, kMiniBatch> batch_cum_bytes;

    SegmentId cur_seg_id = st->current_segment_id;
    uint64_t committed_off = st->current_offset;
    Sequence committed_seq = st->next_sequence;
    size_t committed_cnt = 0;
    uint64_t committed_bytes = 0;

    // Exception-safe progress tracking across batch_cb(): if user callback throws on item `k`,
    // `cb_consumed == k` ensures DrainGuard commits the exact `k` consumed items!
    bool in_callback = false;
    size_t cb_consumed = 0;

    st->has_active_view.store(true, std::memory_order_relaxed);
    struct DrainGuard {
        detail::TailerState* state_ptr;
        detail::QueueImpl* queue_ptr;
        SegmentId& seg_id;
        uint64_t& cur_off;
        Sequence& next_seq;
        size_t& count;
        uint64_t& bytes;
        bool& in_cb;
        size_t& consumed;
        const uint64_t* next_offs_ptr;
        const uint64_t* cum_bytes_ptr;
        ~DrainGuard() noexcept {
            if (in_cb && consumed > 0) [[unlikely]] {
                cur_off = next_offs_ptr[consumed - 1];
                next_seq += consumed;
                count += consumed;
                bytes += cum_bytes_ptr[consumed - 1];
            }
            state_ptr->current_segment_id = seg_id;
            state_ptr->current_offset = cur_off;
            state_ptr->next_sequence = next_seq;
            state_ptr->has_active_view.store(false, std::memory_order_release);
            if (count > 0) {
                queue_ptr->metrics().inc_poll_hits_batch(state_ptr->metrics_stripe, count, bytes);
            }
        }
    } guard{st, queue_.get(), cur_seg_id, committed_off, committed_seq, committed_cnt,
            committed_bytes, in_callback, cb_consumed,
            batch_next_offs.data(), batch_cum_bytes.data()};

    while (committed_cnt < max_records) {
        const size_t want = std::min<size_t>(kMiniBatch, max_records - committed_cnt);
        size_t n = 0;
        uint64_t off = committed_off;
        Sequence seq = committed_seq;
        uint64_t batch_bytes = 0;

        enum class StopReason : uint8_t { BatchFull, NoData, Sealed, Error };
        StopReason stop_reason = StopReason::BatchFull;

        // =====================================================================
        // Pure noexcept register-only scan + SIMD verify (ZERO DrainGuard spills!)
        // =====================================================================
        while (n < want) {
            if (off < kSegmentHeaderSize || (off & (kRecordAlignment - 1ULL)) != 0 ||
                off + sizeof(detail::RecordHeader) > seg_cap) [[unlikely]] {
                stop_reason = StopReason::Error;
                break;
            }

            const auto* hdr = reinterpret_cast<const detail::RecordHeader*>(base + off);
            uint64_t word = 0;
            if (has_init_word) [[unlikely]] {
                word = init_word;
                has_init_word = false;
            } else {
                word = std::atomic_ref<uint64_t>(const_cast<uint64_t&>(hdr->state_word))
                           .load(std::memory_order_acquire);
            }

            // Fast K=4 interleaved SIMD batch verification when >= 4 uniform 64B / 256B records
            // are already committed (backlog/replay). Gated on (committed_cnt + n) >= 1 so caught-up
            // b=1 live tails NEVER probe h1->state_word before verifying Rec[0] (avoiding pulling
            // the producer's active write cache line into MESI Shared mid-write), while replay
            // mini-batches run full K=4 SIMD. Strictly short-circuits sw0 -> sw1 -> sw2 -> sw3.
            if (verify_crc && (committed_cnt + n) >= 1 && (n + 4 <= want)) {
                constexpr uint64_t kSw256 =
                    (uint64_t{static_cast<uint8_t>(detail::RecordState::Committed)} << 60U) |
                    (uint64_t{detail::kRecordFlagHasCrc32c} << 56U) | 256ULL;
                constexpr uint64_t kSw64 =
                    (uint64_t{static_cast<uint8_t>(detail::RecordState::Committed)} << 60U) |
                    (uint64_t{detail::kRecordFlagHasCrc32c} << 56U) | 64ULL;

                if (word == kSw256 && 256ULL <= max_len) {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#if defined(__SSE4_2__) && defined(__AVX2__) && defined(__VPCLMULQDQ__)
                    constexpr bool can_vpclmul = true;
#else
                    const bool can_vpclmul = g_tailer_has_vpclmul;
#endif
                    constexpr uint64_t kRec256 = kRecordHeaderSize + 256ULL;
                    if (can_vpclmul && (seg_cap - off) >= kRec256 * 4ULL + kSealReserveSize) {
                        const auto* h1 =
                            reinterpret_cast<const detail::RecordHeader*>(base + off + kRec256);
                        const uint64_t sw1 =
                            std::atomic_ref<uint64_t>(const_cast<uint64_t&>(h1->state_word))
                                .load(std::memory_order_acquire);
                        if (sw1 == kSw256) {
                            const auto* h2 = reinterpret_cast<const detail::RecordHeader*>(
                                base + off + kRec256 * 2ULL);
                            const uint64_t sw2 =
                                std::atomic_ref<uint64_t>(const_cast<uint64_t&>(h2->state_word))
                                    .load(std::memory_order_acquire);
                            if (sw2 == kSw256) {
                                const auto* h3 = reinterpret_cast<const detail::RecordHeader*>(
                                    base + off + kRec256 * 3ULL);
                                const uint64_t sw3 =
                                    std::atomic_ref<uint64_t>(const_cast<uint64_t&>(h3->state_word))
                                        .load(std::memory_order_acquire);
                                if (sw3 == kSw256) {
                                    if ((seg_cap - off) >= kRec256 * 8ULL + 1024ULL) {
                                        const uint64_t pf_off = off + kRec256 * 8ULL;
                                        _mm_prefetch(
                                            reinterpret_cast<const char*>(base + pf_off + 0),
                                            _MM_HINT_T0);
                                        _mm_prefetch(
                                            reinterpret_cast<const char*>(base + pf_off + 256),
                                            _MM_HINT_T0);
                                        _mm_prefetch(
                                            reinterpret_cast<const char*>(base + pf_off + 512),
                                            _MM_HINT_T0);
                                        _mm_prefetch(
                                            reinterpret_cast<const char*>(base + pf_off + 768),
                                            _MM_HINT_T0);
                                    }
                                    if (verify_4x_256_vpclmul(hdr, h1, h2, h3, word, sw1, sw2, sw3,
                                                              seq)) [[likely]] {
                                        batch[n + 0] = {seq + 0,
                                                        reinterpret_cast<const std::byte*>(hdr) +
                                                            kRecordHeaderSize,
                                                        256U};
                                        batch[n + 1] = {seq + 1,
                                                        reinterpret_cast<const std::byte*>(h1) +
                                                            kRecordHeaderSize,
                                                        256U};
                                        batch[n + 2] = {seq + 2,
                                                        reinterpret_cast<const std::byte*>(h2) +
                                                            kRecordHeaderSize,
                                                        256U};
                                        batch[n + 3] = {seq + 3,
                                                        reinterpret_cast<const std::byte*>(h3) +
                                                            kRecordHeaderSize,
                                                        256U};
                                        batch_next_offs[n + 0] = off + kRec256;
                                        batch_next_offs[n + 1] = off + kRec256 * 2ULL;
                                        batch_next_offs[n + 2] = off + kRec256 * 3ULL;
                                        batch_next_offs[n + 3] = off + kRec256 * 4ULL;
                                        batch_cum_bytes[n + 0] = batch_bytes + 256ULL;
                                        batch_cum_bytes[n + 1] = batch_bytes + 512ULL;
                                        batch_cum_bytes[n + 2] = batch_bytes + 768ULL;
                                        batch_cum_bytes[n + 3] = batch_bytes + 1024ULL;
                                        batch_bytes += 1024ULL;
                                        off += kRec256 * 4ULL;
                                        seq += 4ULL;
                                        n += 4U;
                                        continue;
                                    }
                                }
                            }
                        }
                    }
#endif
                } else if (word == kSw64 && 64ULL <= max_len) {
#if defined(__SSE4_2__) && (defined(__x86_64__) || defined(_M_X64))
                    constexpr uint64_t kRec64 = kRecordHeaderSize + 64ULL;
                    if ((seg_cap - off) >= kRec64 * 4ULL + kSealReserveSize) {
                        const auto* h1 =
                            reinterpret_cast<const detail::RecordHeader*>(base + off + kRec64);
                        const uint64_t sw1 =
                            std::atomic_ref<uint64_t>(const_cast<uint64_t&>(h1->state_word))
                                .load(std::memory_order_acquire);
                        if (sw1 == kSw64) {
                            const auto* h2 = reinterpret_cast<const detail::RecordHeader*>(
                                base + off + kRec64 * 2ULL);
                            const uint64_t sw2 =
                                std::atomic_ref<uint64_t>(const_cast<uint64_t&>(h2->state_word))
                                    .load(std::memory_order_acquire);
                            if (sw2 == kSw64) {
                                const auto* h3 = reinterpret_cast<const detail::RecordHeader*>(
                                    base + off + kRec64 * 3ULL);
                                const uint64_t sw3 =
                                    std::atomic_ref<uint64_t>(const_cast<uint64_t&>(h3->state_word))
                                        .load(std::memory_order_acquire);
                                if (sw3 == kSw64) {
                                    if ((seg_cap - off) >= kRec64 * 8ULL + 384ULL) {
                                        const uint64_t pf_off = off + kRec64 * 8ULL;
                                        _mm_prefetch(reinterpret_cast<const char*>(base + pf_off),
                                                     _MM_HINT_T0);
                                        _mm_prefetch(
                                            reinterpret_cast<const char*>(base + pf_off + 192),
                                            _MM_HINT_T0);
                                    }
                                    if (verify_4x_64_crc32q(hdr, h1, h2, h3, word, sw1, sw2, sw3,
                                                            seq)) [[likely]] {
                                        batch[n + 0] = {seq + 0,
                                                        reinterpret_cast<const std::byte*>(hdr) +
                                                            kRecordHeaderSize,
                                                        64U};
                                        batch[n + 1] = {seq + 1,
                                                        reinterpret_cast<const std::byte*>(h1) +
                                                            kRecordHeaderSize,
                                                        64U};
                                        batch[n + 2] = {seq + 2,
                                                        reinterpret_cast<const std::byte*>(h2) +
                                                            kRecordHeaderSize,
                                                        64U};
                                        batch[n + 3] = {seq + 3,
                                                        reinterpret_cast<const std::byte*>(h3) +
                                                            kRecordHeaderSize,
                                                        64U};
                                        batch_next_offs[n + 0] = off + kRec64;
                                        batch_next_offs[n + 1] = off + kRec64 * 2ULL;
                                        batch_next_offs[n + 2] = off + kRec64 * 3ULL;
                                        batch_next_offs[n + 3] = off + kRec64 * 4ULL;
                                        batch_cum_bytes[n + 0] = batch_bytes + 64ULL;
                                        batch_cum_bytes[n + 1] = batch_bytes + 128ULL;
                                        batch_cum_bytes[n + 2] = batch_bytes + 192ULL;
                                        batch_cum_bytes[n + 3] = batch_bytes + 256ULL;
                                        batch_bytes += 256ULL;
                                        off += kRec64 * 4ULL;
                                        seq += 4ULL;
                                        n += 4U;
                                        continue;
                                    }
                                }
                            }
                        }
                    }
#endif
                }
            }

            // General single-record path (caught-up live 1..3 records, mixed sizes, CRC=OFF, errors).
            const uint8_t state_raw = detail::decode_state_raw(word);

            if (state_raw == static_cast<uint8_t>(detail::RecordState::Committed)) [[likely]] {
                const uint8_t flags = detail::decode_flags(word);
                const uint64_t payload_len = detail::decode_payload_length(word);
                if ((flags & ~detail::kRecordFlagHasCrc32c) != 0U ||
                    payload_len > max_len) [[unlikely]] {
                    stop_reason = StopReason::Error;
                    break;
                }

                const uint64_t padded_len = (payload_len + (kRecordAlignment - 1ULL)) &
                                            ~(kRecordAlignment - 1ULL);
                const uint64_t total_size = kRecordHeaderSize + padded_len;
                if (total_size > seg_cap - off ||
                    (seg_cap - (off + total_size)) < kSealReserveSize) [[unlikely]] {
                    stop_reason = StopReason::Error;
                    break;
                }

                const uint64_t next_off = off + total_size;
#if defined(__x86_64__) || defined(_M_X64)
                // Only prefetch ahead once we know there is a multi-record backlog (n >= 2),
                // preventing caught-up 1P1C live drain() from pulling Rec[i+1] into S-state mid-write!
                if (n >= 2) {
                    _mm_prefetch(reinterpret_cast<const char*>(base + next_off), _MM_HINT_T0);
                }
#endif
                const uint64_t rseq = hdr->sequence;
                const uint32_t pcrc = hdr->payload_crc32c;
                const uint32_t hcrc = hdr->header_crc32c;
                const uint64_t aux = hdr->aux;
                const auto* payload_ptr =
                    reinterpret_cast<const std::byte*>(base + off + kRecordHeaderSize);
                const bool do_payload_crc =
                    verify_crc && ((flags & detail::kRecordFlagHasCrc32c) != 0U);

                if (rseq != seq ||
                    !verify_header_and_payload_crc_ilp(
                        word, rseq, pcrc, hcrc, aux, payload_ptr,
                        static_cast<size_t>(payload_len), do_payload_crc)) [[unlikely]] {
                    stop_reason = StopReason::Error;
                    break;
                }

                batch_bytes += payload_len;
                batch[n] = {rseq, payload_ptr, static_cast<size_t>(payload_len)};
                batch_next_offs[n] = next_off;
                batch_cum_bytes[n] = batch_bytes;
                off = next_off;
                ++seq;
                ++n;
                continue;
            }

            if (state_raw <= static_cast<uint8_t>(detail::RecordState::Writing)) [[likely]] {
                stop_reason = StopReason::NoData;
                break;
            }

            if (state_raw == static_cast<uint8_t>(detail::RecordState::Sealed)) {
                stop_reason = StopReason::Sealed;
                break;
            }

            stop_reason = StopReason::Error;
            break;
        }

        // Deliver verified mini-batch via 1 indirect batch_cb() call!
        if (n > 0) {
            cb_consumed = 0;
            in_callback = true;
            const bool keep_going = batch_cb(ctx, cur_seg_id, batch.data(), n, &cb_consumed);
            in_callback = false;
            if (cb_consumed > 0) [[likely]] {
                committed_off = batch_next_offs[cb_consumed - 1];
                committed_seq += cb_consumed;
                committed_cnt += cb_consumed;
                committed_bytes += batch_cum_bytes[cb_consumed - 1];
            }
            if (!keep_going) {
                return committed_cnt;
            }
        }

        if (stop_reason == StopReason::BatchFull) {
            continue;
        }
        if (stop_reason == StopReason::NoData) {
            if (committed_cnt == 0) {
                queue_->metrics().inc_poll_empty(st->metrics_stripe);
            }
            return committed_cnt;
        }
        if (stop_reason == StopReason::Sealed) {
            auto roll_res = drain_roll_segment_slow(
                queue_.get(), st, seg, base, seg_cap, cur_seg_id, committed_off,
                committed_seq, max_len, committed_cnt);
            if (!roll_res) {
                return roll_res.status();
            }
            if (roll_res.value() > 0) {
                return roll_res.value();
            }
            continue;
        }
        return drain_error_slow(seg, committed_off, committed_seq, max_len,
                                verify_crc, committed_cnt);
    }

    return committed_cnt;
}

CP_COLD_NOINLINE
static Result<Sequence> poll_copy_slow_path(detail::QueueImpl* queue,
                                            detail::TailerState* state,
                                            std::vector<std::byte>& out_payload) {
    const bool verify_crc = (queue->config().checksum_mode == ChecksumMode::Crc32c);
    const uint64_t max_len = queue->config().max_message_size;

    while (true) {
        if (!state->cached_segment ||
            state->cached_segment->segment_id() != state->current_segment_id) {
            auto seg_res = queue->get_or_open_segment(state->current_segment_id, false);
            if (!seg_res) {
                return seg_res.status();
            }
            state->reset_cached_pin(seg_res.value());
        } else if (state->cached_seg_base == nullptr) {
            state->reset_cached_pin(state->cached_segment);
        }

        auto slot = state->cached_segment->inspect_slot(
            state->current_offset, state->next_sequence, max_len, verify_crc);

        if (slot.kind == detail::ReadRecordResult::Kind::Committed) {
            out_payload.resize(slot.payload.size());
            if (!slot.payload.empty()) {
                std::memcpy(out_payload.data(), slot.payload.data(), slot.payload.size());
            }
            state->current_offset = slot.next_offset;
            state->next_sequence = slot.sequence + 1;
            queue->metrics().inc_poll_hits(state->metrics_stripe, slot.payload.size());
            return slot.sequence;
        }

        if (slot.kind == detail::ReadRecordResult::Kind::NoData) {
            queue->metrics().inc_poll_empty(state->metrics_stripe);
            return Status::Error(ErrorCode::NoData);
        }

        if (slot.kind == detail::ReadRecordResult::Kind::Sealed) {
            auto next_seg = queue->get_or_open_segment(slot.sealed.next_segment_id, false);
            if (!next_seg) {
                return next_seg.status();
            }
            if (next_seg.value()->base_sequence() != slot.sealed.next_base_sequence) [[unlikely]] {
                return Status::Error(ErrorCode::CorruptedData,
                                     "sealed next_base_sequence does not match next segment header");
            }
            state->reset_cached_pin(next_seg.value());
            state->current_segment_id = slot.sealed.next_segment_id;
            state->current_offset = kSegmentHeaderSize;
            continue;
        }

        return slot.to_error_status();
    }
}

Result<Sequence> Tailer::poll_copy(std::vector<std::byte>& out_payload) {
    if (!valid()) [[unlikely]] {
        return make_poll_copy_error(ErrorCode::InvalidArgument, "tailer is not valid");
    }
    detail::TailerState* st = state_;
    if (st->has_active_view.load(std::memory_order_acquire)) [[unlikely]] {
        return make_poll_copy_error(ErrorCode::ActiveView,
                                    "cannot poll_copy while a previous ReadView is still active");
    }

    const uint8_t* const base = st->cached_seg_base;
    const uint64_t seg_cap = st->cached_seg_cap;
    const uint64_t off = st->current_offset;
    if (base == nullptr || off + sizeof(detail::RecordHeader) > seg_cap) [[unlikely]] {
        return poll_copy_slow_path(queue_.get(), st, out_payload);
    }

    const auto* hdr = reinterpret_cast<const detail::RecordHeader*>(base + off);
    const uint64_t word =
        std::atomic_ref<uint64_t>(const_cast<uint64_t&>(hdr->state_word))
            .load(std::memory_order_acquire);
    const uint8_t state_raw = detail::decode_state_raw(word);

    if (state_raw == static_cast<uint8_t>(detail::RecordState::Committed)) [[likely]] {
        const uint8_t flags = detail::decode_flags(word);
        const uint64_t payload_len = detail::decode_payload_length(word);
        const auto& cfg = queue_->config();
        const uint64_t max_len = cfg.max_message_size;

        if ((flags & ~detail::kRecordFlagHasCrc32c) == 0U && payload_len <= max_len) [[likely]] {
            const uint64_t padded_len = (payload_len + (kRecordAlignment - 1ULL)) &
                                        ~(kRecordAlignment - 1ULL);
            const uint64_t total_size = kRecordHeaderSize + padded_len;
            if (total_size <= seg_cap - off &&
                (seg_cap - (off + total_size)) >= kSealReserveSize) [[likely]] {
                const uint64_t rseq = hdr->sequence;
                const uint32_t pcrc = hdr->payload_crc32c;
                const uint32_t hcrc = hdr->header_crc32c;
                const uint64_t aux = hdr->aux;
                const auto* payload_ptr =
                    reinterpret_cast<const std::byte*>(hdr) + kRecordHeaderSize;
                const bool do_payload_crc =
                    (cfg.checksum_mode == ChecksumMode::Crc32c) &&
                    ((flags & detail::kRecordFlagHasCrc32c) != 0U);

                if (rseq == st->next_sequence &&
                    verify_header_and_payload_crc_ilp(
                        word, rseq, pcrc, hcrc, aux, payload_ptr,
                        static_cast<size_t>(payload_len), do_payload_crc)) [[likely]] {
                    const size_t sz = static_cast<size_t>(payload_len);
                    out_payload.resize(sz);
                    if (sz > 0) {
                        std::memcpy(out_payload.data(), payload_ptr, sz);
                    }
                    st->current_offset = off + total_size;
                    st->next_sequence = rseq + 1;
                    queue_->metrics().inc_poll_hits(st->metrics_stripe, payload_len);
                    return rseq;
                }
            }
        }
        return poll_copy_slow_path(queue_.get(), st, out_payload);
    }

    if (state_raw <= static_cast<uint8_t>(detail::RecordState::Writing)) [[likely]] {
        queue_->metrics().inc_poll_empty(st->metrics_stripe);
        return Status::Error(ErrorCode::NoData);
    }

    return poll_copy_slow_path(queue_.get(), st, out_payload);
}

Result<ReadView> Tailer::poll_wait(std::chrono::nanoseconds timeout) {
    if (!valid()) [[unlikely]] {
        return make_poll_error(ErrorCode::InvalidArgument, "tailer is not valid");
    }

    // Fast path: try poll() ONCE BEFORE calling steady_clock::now() (-16.25 ns when ready)!
    {
        auto first = poll();
        if (first.ok() || first.error_code() != ErrorCode::NoData) [[likely]] {
            if (first.ok()) {
                state_->wait_strategy.reset_on_hit();
            }
            return first;
        }
    }

    if (timeout.count() <= 0) {
        return Status::Error(ErrorCode::NoData);
    }

    const auto start_now = std::chrono::steady_clock::now();
    const uint64_t start_now_ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(start_now.time_since_epoch()).count());
    state_->wait_strategy.begin_wait(start_now_ns);
    const auto deadline = start_now + timeout;
    const uint32_t clock_check_stride =
        (timeout < std::chrono::microseconds(10)) ? 4U : 32U;
    uint32_t spins_since_clock = 0;

    while (true) {
        const uint64_t* slot_ptr =
            (state_->cached_seg_base != nullptr &&
             state_->current_offset + sizeof(detail::RecordHeader) <= state_->cached_seg_cap)
                ? &reinterpret_cast<const detail::RecordHeader*>(
                       state_->cached_seg_base + state_->current_offset)
                       ->state_word
                : ((state_->cached_segment &&
                    state_->cached_segment->segment_id() == state_->current_segment_id)
                       ? state_->cached_segment->state_word_ptr(state_->current_offset)
                       : nullptr);

        // Spin / WAITPKG UMWAIT directly on state_word_ptr without constructing Result<ReadView>
        // or calling steady_clock::now() on every iteration!
        bool need_futex = false;
        while (true) {
            if (slot_ptr != nullptr) {
                const uint64_t word =
                    std::atomic_ref<uint64_t>(*const_cast<uint64_t*>(slot_ptr))
                        .load(std::memory_order_acquire);
                if (detail::decode_state_raw(word) >=
                    static_cast<uint8_t>(detail::RecordState::Committed)) {
                    break;
                }
            }

            uint64_t remaining_ns = 0;
            const bool check_clock =
                !state_->wait_strategy.in_spin_phase() ||
                (++spins_since_clock >= clock_check_stride);
            if (check_clock) {
                spins_since_clock = 0;
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) {
                    return Status::Error(ErrorCode::NoData);
                }
                remaining_ns = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now).count());
            }

            if (state_->wait_strategy.step_nonblocking(slot_ptr, remaining_ns)) {
                need_futex = true;
                break;
            }
            if (slot_ptr == nullptr) {
                break;
            }
        }

        if (!need_futex) {
            auto res = poll();
            if (res.ok()) {
                state_->wait_strategy.reset_on_hit();
                return res;
            }
            if (res.error_code() != ErrorCode::NoData) {
                return res;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return Status::Error(ErrorCode::NoData);
            }
            continue;
        }

        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return Status::Error(ErrorCode::NoData);
        }

        const auto remaining =
            std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now);
        const uint64_t now_ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count());
        const auto wait_ns = state_->wait_strategy.next_futex_timeout(remaining, now_ns);

        auto* notify_ptr = queue_->control().notify_seq_ptr();
        auto* waiters_ptr = queue_->control().waiter_count_ptr();
        if (notify_ptr != nullptr && waiters_ptr != nullptr && wait_ns.count() > 0) {
            const uint32_t observed = notify_ptr->load(std::memory_order_acquire);
            waiters_ptr->fetch_add(1, std::memory_order_seq_cst);
            // Cross-process asymmetric Dekker barrier for ExclusiveAppender (MEMBARRIER_CMD_GLOBAL_EXPEDITED):
            // Orders writer's plain release state_word store before its relaxed waiter_count load!
            WaitStrategy::membarrier_global_expedited_if_active(
                queue_->control().exclusive_membarrier_ptr());
            // Dekker re-check AFTER seq_cst waiter_count++ & optional global membarrier prevents lost wakeups!
            auto recheck = poll();
            if (recheck.ok() || recheck.error_code() != ErrorCode::NoData) {
                waiters_ptr->fetch_sub(1, std::memory_order_release);
                if (recheck.ok()) {
                    state_->wait_strategy.reset_on_hit();
                }
                return recheck;
            }
            WaitStrategy::futex_wait(notify_ptr, observed, wait_ns);
            waiters_ptr->fetch_sub(1, std::memory_order_release);
        } else if (wait_ns.count() > 0) {
            std::this_thread::sleep_for(
                std::min(wait_ns, std::chrono::nanoseconds(50'000)));
        }

        auto after_wake = poll();
        if (after_wake.ok()) {
            state_->wait_strategy.reset_on_hit();
            return after_wake;
        }
        if (after_wake.error_code() != ErrorCode::NoData) {
            return after_wake;
        }
    }
}

Status Tailer::seek(Sequence target_sequence) {
    if (!valid()) {
        return Status::Error(ErrorCode::InvalidArgument, "tailer is not valid");
    }
    if (state_->has_active_view.load(std::memory_order_acquire)) {
        return Status::Error(ErrorCode::ActiveView,
                             "cannot seek while a ReadView is active");
    }
    if (state_->is_named) {
        return Status::Error(ErrorCode::Unsupported,
                             "seek() is restricted to anonymous tailers; open an anonymous tailer for ad-hoc replay");
    }

    auto loc = queue_->locate_sequence_lockfree(target_sequence);
    if (!loc) {
        return loc.status();
    }

    state_->reset_cached_pin(loc.value().segment);
    state_->current_segment_id = loc.value().segment_id;
    state_->current_offset = loc.value().offset;
    state_->next_sequence = target_sequence;
    return Status::Ok();
}

Status Tailer::seek_to_start() {
    return seek(0);
}

Status Tailer::seek_to_end() {
    if (!valid()) {
        return Status::Error(ErrorCode::InvalidArgument, "tailer is not valid");
    }
    if (state_->has_active_view.load(std::memory_order_acquire)) {
        return Status::Error(ErrorCode::ActiveView,
                             "cannot seek_to_end while a ReadView is active");
    }
    if (state_->is_named) {
        return Status::Error(ErrorCode::Unsupported,
                             "seek_to_end() is restricted to anonymous tailers");
    }
    auto tail = queue_->scan_committed_tail_lockfree();
    if (!tail) {
        return tail.status();
    }
    state_->reset_cached_pin(tail.value().segment);
    state_->current_segment_id = tail.value().segment_id;
    state_->current_offset = tail.value().offset;
    state_->next_sequence = tail.value().next_sequence;
    return Status::Ok();
}

Status Tailer::checkpoint() {
    if (!valid()) {
        return Status::Error(ErrorCode::InvalidArgument, "tailer is not valid");
    }
    if (!state_->is_named) {
        return Status::Error(ErrorCode::Unsupported,
                             "checkpoint() is only supported for named subscriptions");
    }
    if (state_->has_active_view.load(std::memory_order_acquire)) {
        return Status::Error(ErrorCode::ActiveView,
                             "cannot checkpoint while a ReadView is active; process and advance() first");
    }

    const uint64_t next_gen = state_->checkpoint_generation + 1;
    const Sequence target_next = state_->next_sequence;
    auto st = detail::CheckpointStore::save(
        queue_->subscriptions_dir(), state_->name, queue_->queue_id(), target_next, next_gen);
    if (!st.ok()) {
        return st;
    }
    state_->checkpoint_generation = next_gen;
    state_->last_checkpointed = target_next;
    queue_->metrics().inc_checkpoint_saves();
    return Status::Ok();
}

Sequence Tailer::next_sequence() const noexcept {
    return state_ ? state_->next_sequence : 0;
}

std::optional<Sequence> Tailer::last_checkpointed_sequence() const noexcept {
    return state_ ? state_->last_checkpointed : std::nullopt;
}

bool Tailer::is_named() const noexcept {
    return state_ ? state_->is_named : false;
}

std::string_view Tailer::name() const noexcept {
    return state_ ? std::string_view(state_->name) : std::string_view{};
}

QueueId Tailer::queue_id() const noexcept {
    return queue_ ? queue_->queue_id() : QueueId{};
}

}  // namespace chroniclepulse
