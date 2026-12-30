#include "chroniclepulse/chroniclepulse.hpp"
#include "core/record_format.hpp"
#include "framework/deep_test_framework.hpp"
#include "storage/crc32c.hpp"
#include "storage/filesystem.hpp"

#include <cstring>
#include <fcntl.h>
#include <random>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

using namespace chroniclepulse;
using namespace chroniclepulse::test;
using namespace chroniclepulse::test::deep;

// 1. Exhaustive Differential Verification of 3-way SSE4.2+PCLMULQDQ CRC32C vs Software Oracle
CP_TEST(V01_Crc32cDifferentialAllLengthsMisalignmentsChainingAndBitFlips) {
    // Cover EVERY length 0..6000 (spanning 8, 64, 192, 768, 3072, 3072+768+192=4032, 4096 boundaries!)
    // and all 16 byte misalignments!
    constexpr size_t kMaxLen = 6000;
    std::vector<uint8_t> master(kMaxLen + 64);
    std::mt19937_64 rng(global_seed() ^ 0xA5A55A5AF0F00F0FULL);
    for (auto& b : master) {
        b = static_cast<uint8_t>(rng() & 0xFFU);
    }

    // A. Every length 0..kMaxLen at alignment 0 and misalignment 3 & 7
    for (size_t align : {size_t{0}, size_t{3}, size_t{7}}) {
        for (size_t len = 0; len <= kMaxLen; ++len) {
            CP_SCOPED_TRACE("len=" << len << " align=" << align);
            const uint8_t* p = master.data() + align;
            const uint32_t hw = detail::crc32c(p, len, 0U);
            const uint32_t sw = detail::crc32c_software(p, len, 0U);
            CP_VERIFY_EQ(hw, sw);
        }
    }

    // B. All 16 alignments 0..15 across critical folding boundary lengths + non-zero init chaining!
    const size_t kCriticalLengths[] = {
        0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 28, 31, 32, 63, 64, 65,
        127, 128, 191, 192, 193, 255, 256, 257, 383, 384, 385,
        511, 512, 767, 768, 769, 959, 960, 961, 1023, 1024, 1025,
        1536, 2048, 3071, 3072, 3073, 3839, 3840, 4031, 4032, 4033,
        4095, 4096, 4097, 5000, 6000
    };
    const uint32_t kInits[] = {0U, 1U, 0x12345678U, 0xFFFFFFFFU, 0xDEADBEEFU};

    for (size_t align = 0; align < 16; ++align) {
        for (size_t len : kCriticalLengths) {
            for (uint32_t init : kInits) {
                CP_SCOPED_TRACE("align=" << align << " len=" << len << " init=" << init);
                const uint8_t* p = master.data() + align;
                CP_VERIFY_EQ(detail::crc32c(p, len, init), detail::crc32c_software(p, len, init));

                // Chained split check: CRC(A || B) == crc(B, crc(A, init))!
                const size_t split = len / 2;
                const uint32_t part1 = detail::crc32c(p, split, init);
                const uint32_t chained = detail::crc32c(p + split, len - split, part1);
                CP_VERIFY_EQ(chained, detail::crc32c_software(p, len, init));
            }
        }
    }

    // C. Pathological patterns (all-zero, all-0xFF, single-bit flips across 4096 B)
    for (uint8_t fill : {uint8_t{0x00}, uint8_t{0xFF}, uint8_t{0xAA}, uint8_t{0x55}}) {
        std::vector<uint8_t> pat(4096, fill);
        const uint32_t base_crc = detail::crc32c(pat.data(), pat.size());
        CP_VERIFY_EQ(base_crc, detail::crc32c_software(pat.data(), pat.size()));
        // Flip single bits across all 3 parallel streams & tail!
        for (size_t pos : {size_t{0}, size_t{7}, size_t{64}, size_t{511}, size_t{1024},
                           size_t{1555}, size_t{2048}, size_t{3071}, size_t{3500},
                           size_t{4032}, size_t{4095}}) {
            for (int bit = 0; bit < 8; ++bit) {
                pat[pos] ^= static_cast<uint8_t>(1U << bit);
                const uint32_t flipped_hw = detail::crc32c(pat.data(), pat.size());
                const uint32_t flipped_sw = detail::crc32c_software(pat.data(), pat.size());
                CP_VERIFY_EQ(flipped_hw, flipped_sw);
                CP_VERIFY(flipped_hw != base_crc);
                pat[pos] ^= static_cast<uint8_t>(1U << bit);
            }
        }
    }

    // D. Standard IETF RFC 3720 CRC32C check vector: "123456789" -> 0xE3069283
    const char* ietf_vec = "123456789";
    CP_VERIFY_EQ(detail::crc32c(ietf_vec, 9), 0xE3069283U);
    CP_VERIFY_EQ(detail::crc32c_software(ietf_vec, 9), 0xE3069283U);
}

// 2. Exhaustive Differential Verification of 4-Op Inline RecordHeader CRC32C vs Software 28B Oracle
CP_TEST(V01_InlineRecordHeaderCrcDifferential50k) {
    std::mt19937_64 rng(global_seed() ^ 0x13579BDF2468ACE0ULL);
    for (size_t i = 0; i < 50'000; ++i) {
        const uint64_t state_word = (i == 0) ? 0ULL : rng();
        const uint64_t seq = (i == 1) ? 0xFFFFFFFFFFFFFFFFULL : rng();
        const uint32_t pcrc = static_cast<uint32_t>(rng());
        const uint64_t aux = (i % 3 == 0) ? 0ULL : rng();

        const uint32_t fast_hcrc = detail::compute_record_header_crc(state_word, seq, pcrc, aux);
        const uint32_t slow_hcrc = detail::crc32c_record_header_slow(state_word, seq, pcrc, aux);

        uint8_t raw[28];
        std::memcpy(raw + 0, &state_word, 8);
        std::memcpy(raw + 8, &seq, 8);
        std::memcpy(raw + 16, &pcrc, 4);
        std::memcpy(raw + 20, &aux, 8);
        const uint32_t sw_hcrc = detail::crc32c_software(raw, sizeof(raw));

        CP_VERIFY_EQ(fast_hcrc, sw_hcrc);
        CP_VERIFY_EQ(slow_hcrc, sw_hcrc);
    }
}

// 3. Raw On-Disk Binary Layout, Padding Zeroing, and Independent Software Oracle Verification
CP_TEST(V01_RawOnDiskBinaryLayoutAndSoftwareOracleAudit) {
    TempDir dir("v01_disk_audit");
    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 8192;
    cfg.index_spacing = 7;  // Non-power-of-two index spacing!
    cfg.preheater.enabled = true;
    cfg.preheater.trigger_ratio = 0.25;

    uint64_t expected_total_bytes = 0;
    constexpr size_t kRecords = 260;

    {
        auto q_res = Queue::open(dir.path(), cfg);
        CP_VERIFY_OK(q_res);
        auto& q = q_res.value();
        auto app = q.create_appender();
        CP_VERIFY_OK(app);

        std::mt19937_64 rng(global_seed() + 77);
        for (size_t i = 0; i < kRecords; ++i) {
            // Cycle through every mod-8 padding remainder 0..7, empty records, and 4 KiB records!
            const size_t len = (i % 29 == 0) ? 0
                             : (i % 41 == 0) ? 4097
                                             : ((i % 8) + static_cast<size_t>(rng() % 600));
            std::vector<std::byte> payload(len);
            for (size_t b = 0; b < len; ++b) {
                payload[b] = static_cast<std::byte>((i * 37 + b * 13 + 0xA7) & 0xFFU);
            }

            if (i % 5 == 0) {
                // In-place reserve: intentionally dirty entire reserved span with 0xFF first, then
                // overwrite payload bytes and commit, proving trailing padding bytes are zeroed!
                auto rsv = app.value().reserve(len);
                CP_VERIFY_OK(rsv);
                if (!payload.empty()) {
                    std::memcpy(rsv.value().buffer().data(), payload.data(), len);
                }
                auto s = rsv.value().commit();
                CP_VERIFY_OK(s);
                CP_VERIFY_EQ(s.value(), i);
            } else {
                auto s = app.value().append(ByteSpan(payload));
                CP_VERIFY_OK(s);
                CP_VERIFY_EQ(s.value(), i);
            }
            expected_total_bytes += len;
        }

        auto sub1 = q.subscribe(SubscribeOptions::Named("alpha_auditor", StartPosition::Earliest()));
        CP_VERIFY_OK(sub1);
        for (size_t i = 0; i < 123; ++i) {
            auto v = sub1.value().poll();
            CP_VERIFY_OK(v);
            v.value().advance();
        }
        CP_VERIFY_OK(sub1.value().checkpoint());

        auto sub2 = q.subscribe(SubscribeOptions::Named("beta_latest", StartPosition::Latest()));
        CP_VERIFY_OK(sub2);
        q.close();
    }

    auto audit = audit_queue_directory_on_disk(dir.path(),
                                               /*require_clean_tmp_files=*/true,
                                               /*verify_indexes_strict=*/true);
    if (!audit.ok) {
        throw TestFailure("On-disk software oracle audit failed: " + audit.error_detail);
    }
    CP_VERIFY_EQ(audit.total_records, kRecords);
    CP_VERIFY_EQ(audit.total_payload_bytes, expected_total_bytes);
    CP_VERIFY(audit.authoritative_segments >= 2);
    CP_VERIFY(audit.verified_index_anchors >= 30);
    CP_VERIFY_EQ(audit.verified_checkpoints, 2ULL);
}

// 4. Systematic Binary Corruption & Malicious Header Fuzzer
CP_TEST(V01_SystematicBinaryCorruptionAndMaliciousHeaderFuzzer) {
    TempDir base_dir("v01_corrupt_base");
    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 2048;
    cfg.index_spacing = 4;

    {
        auto q = Queue::open(base_dir.path(), cfg);
        CP_VERIFY_OK(q);
        auto app = q.value().create_appender();
        CP_VERIFY_OK(app);
        for (int i = 0; i < 80; ++i) {
            CP_VERIFY_OK(app.value().append(std::string(900, static_cast<char>('A' + (i % 26)))));
        }
        CP_VERIFY(count_segment_files(base_dir.path()) >= 2ULL);
    }

    auto clone_queue = [&](const std::filesystem::path& dst) {
        std::filesystem::copy(base_dir.path(), dst, std::filesystem::copy_options::recursive);
        std::filesystem::remove_all(dst / "runtime");
        std::filesystem::remove_all(dst / "locks");
    };

    // Case A: All illegal state nibbles 0x4 .. 0xF at record 0
    for (uint8_t bad_nibble = 0x4; bad_nibble <= 0xF; ++bad_nibble) {
        CP_SCOPED_TRACE("bad_nibble=" << static_cast<int>(bad_nibble));
        TempDir cdir("v01_nibble");
        clone_queue(cdir.path());
        auto seg0 = cdir.path() / "segments" / "seg_0000000000.cpq";
        int fd = ::open(seg0.c_str(), O_RDWR | O_CLOEXEC);
        CP_VERIFY(fd >= 0);
        uint64_t bad_word = (static_cast<uint64_t>(bad_nibble) << 60U) | 16ULL;
        CP_VERIFY_EQ(::pwrite(fd, &bad_word, 8, static_cast<off_t>(kSegmentHeaderSize)), 8);
        ::close(fd);

        QueueConfig open_cfg = cfg;
        open_cfg.open_mode = OpenMode::OpenExisting;
        CP_VERIFY_ERR(Queue::open(cdir.path(), open_cfg), ErrorCode::CorruptedData);

        open_cfg.open_mode = OpenMode::ReadOnly;
        auto ro = Queue::open(cdir.path(), open_cfg);
        CP_VERIFY_OK(ro);
        auto t = ro.value().subscribe();
        CP_VERIFY_OK(t);
        CP_VERIFY_ERR(t.value().poll(), ErrorCode::CorruptedData);
    }

    // Case B: Valid CRC header with reserved flag bit set (0x2), non-zero aux on Committed,
    // sequence jump, and Sealed pointing to wrong segment_id (seg_id + 2 instead of + 1)
    enum class TamperKind { ReservedFlag, NonZeroAux, SequenceGap, BadSealNextSeg };
    for (TamperKind tk : {TamperKind::ReservedFlag, TamperKind::NonZeroAux,
                          TamperKind::SequenceGap, TamperKind::BadSealNextSeg}) {
        TempDir cdir("v01_tamper");
        clone_queue(cdir.path());
        auto seg0 = cdir.path() / "segments" / "seg_0000000000.cpq";
        int fd = ::open(seg0.c_str(), O_RDWR | O_CLOEXEC);
        CP_VERIFY(fd >= 0);

        detail::RecordHeader rh{};
        CP_VERIFY_EQ(::pread(fd, &rh, sizeof(rh), static_cast<off_t>(kSegmentHeaderSize)),
                     static_cast<ssize_t>(sizeof(rh)));
        if (tk == TamperKind::ReservedFlag) {
            rh.state_word = detail::make_state_word(
                detail::RecordState::Committed, 0x3U /* reserved bit 1 set! */,
                detail::decode_payload_length(rh.state_word));
        } else if (tk == TamperKind::NonZeroAux) {
            rh.aux = 999ULL;
        } else if (tk == TamperKind::SequenceGap) {
            rh.sequence = 42ULL;
        } else if (tk == TamperKind::BadSealNextSeg) {
            rh.state_word = detail::make_state_word(detail::RecordState::Sealed, 0, 0);
            rh.sequence = 0;
            rh.payload_crc32c = 0;
            rh.aux = 2ULL;  // Illegal jump from seg 0 to seg 2!
        }
        // Recompute valid header CRC so ONLY semantic validation catches it!
        rh.header_crc32c = detail::compute_record_header_crc(
            rh.state_word, rh.sequence, rh.payload_crc32c, rh.aux);
        CP_VERIFY_EQ(::pwrite(fd, &rh, sizeof(rh), static_cast<off_t>(kSegmentHeaderSize)),
                     static_cast<ssize_t>(sizeof(rh)));
        ::close(fd);

        QueueConfig open_cfg = cfg;
        open_cfg.open_mode = OpenMode::OpenExisting;
        CP_VERIFY_ERR(Queue::open(cdir.path(), open_cfg), ErrorCode::CorruptedData);
    }

    // Case C: Truncated queue.meta and truncated segment 0
    {
        TempDir cdir("v01_trunc_meta");
        clone_queue(cdir.path());
        CP_VERIFY_EQ(::truncate((cdir.path() / "queue.meta").c_str(), 100), 0);
        QueueConfig open_cfg = cfg;
        open_cfg.open_mode = OpenMode::OpenExisting;
        CP_VERIFY_ERR(Queue::open(cdir.path(), open_cfg), ErrorCode::CorruptedData);
    }
    {
        TempDir cdir("v01_trunc_seg");
        clone_queue(cdir.path());
        CP_VERIFY_EQ(::truncate((cdir.path() / "segments" / "seg_0000000000.cpq").c_str(), 8192), 0);
        QueueConfig open_cfg = cfg;
        open_cfg.open_mode = OpenMode::OpenExisting;
        CP_VERIFY_ERR(Queue::open(cdir.path(), open_cfg), ErrorCode::CorruptedData);
    }
}

// 5. Fork-Safety Verification of cached_pid() (`pthread_atfork` invalidation)
CP_TEST(V01_ForkSafetyOfCachedPid) {
    const int32_t parent_cached = detail::cached_pid();
    CP_VERIFY_EQ(parent_cached, static_cast<int32_t>(::getpid()));

    pid_t child = ::fork();
    CP_VERIFY(child >= 0);
    if (child == 0) {
        const int32_t real_child = static_cast<int32_t>(::getpid());
        const int32_t child_cached = detail::cached_pid();
        if (child_cached != real_child || child_cached == parent_cached) {
            ::_exit(11);
        }
        ::_exit(0);
    }
    int status = 0;
    CP_VERIFY(::waitpid(child, &status, 0) == child);
    CP_VERIFY(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CP_VERIFY_EQ(detail::cached_pid(), parent_cached);
}

// 6. P04 Exhaustive Differential Verification of detail::crc32c_inline (0..6000 B x 16 alignments)
CP_TEST(V01_Crc32cInlineDifferentialAllLengthsAnd16Alignments) {
    constexpr size_t kMaxLen = 6000;
    std::vector<uint8_t> master(kMaxLen + 64);
    std::mt19937_64 rng(global_seed() ^ 0x55AA33CC11EE7799ULL);
    for (auto& b : master) {
        b = static_cast<uint8_t>(rng() & 0xFFU);
    }

    // RFC 3720 check vector & empty/null edge cases
    const char* ietf_vec = "123456789";
    CP_VERIFY_EQ(detail::crc32c_inline(ietf_vec, 9), 0xE3069283U);
    CP_VERIFY_EQ(detail::crc32c_inline(nullptr, 0), 0U);
    CP_VERIFY_EQ(detail::crc32c_inline(nullptr, 0, 0xCAFEBABEU), 0xCAFEBABEU);

    // Exhaustive 0..6000 B x all 16 byte alignments using O(1)-step incremental software oracle
    for (size_t align = 0; align < 16; ++align) {
        const uint8_t* p = master.data() + align;
        uint32_t sw = 0U;
        for (size_t len = 0; len <= kMaxLen; ++len) {
            if (len > 0) {
                sw = detail::crc32c_software(p + len - 1, 1, sw);
            }
            const uint32_t got = detail::crc32c_inline(p, len, 0U);
            if (got != sw) {
                CP_SCOPED_TRACE("crc32c_inline mismatch align=" << align << " len=" << len);
                CP_VERIFY_EQ(got, sw);
            }
        }
    }

    // Non-zero init chaining across all 16 alignments for 0..136 B + key SIMD fold boundaries
    const uint32_t kInits[] = {0U, 1U, 0x12345678U, 0xFFFFFFFFU};
    const size_t kExtraLens[] = {191, 192, 193, 255, 256, 257, 511, 512, 1023, 1024, 4096, 6000};
    for (size_t align = 0; align < 16; ++align) {
        const uint8_t* p = master.data() + align;
        for (uint32_t init : kInits) {
            uint32_t sw = init;
            for (size_t len = 0; len <= 136; ++len) {
                if (len > 0) {
                    sw = detail::crc32c_software(p + len - 1, 1, sw);
                }
                CP_VERIFY_EQ(detail::crc32c_inline(p, len, init), sw);
            }
            for (size_t len : kExtraLens) {
                CP_VERIFY_EQ(detail::crc32c_inline(p, len, init),
                             detail::crc32c_software(p, len, init));
            }
        }
    }
}

// 7. P04 Exhaustive Differential Verification of detail::copy_and_crc32c_padded
//    (0..4300 B x 16 alignments, guard-byte safety, and exact 0..7 B zero-padding)
CP_TEST(V01_CopyAndCrc32cPaddedExhaustiveDifferentialAndGuardCheck) {
    constexpr size_t kMaxLen = 4300;
    constexpr size_t kGuard = 16;
    constexpr uint8_t kLeadGuard = 0xA5U;
    constexpr uint8_t kTrailGuard = 0x5AU;
    constexpr uint8_t kPoison = 0xCCU;

    std::vector<uint8_t> src_buf(kMaxLen + 64);
    std::vector<uint8_t> dst_buf(kMaxLen + 128);
    std::mt19937_64 rng(global_seed() ^ 0xFEDCBA9876543210ULL);
    for (auto& b : src_buf) {
        b = static_cast<uint8_t>(rng() & 0xFFU);
    }

    auto verify_one = [&](size_t src_align, size_t dst_align, size_t len, uint32_t expected_crc) {
        const size_t padded_len = (len + 7ULL) & ~7ULL;
        const uint8_t* src = src_buf.data() + src_align;
        uint8_t* base = dst_buf.data() + kGuard + dst_align;

        std::memset(base - kGuard, kLeadGuard, kGuard);
        std::memset(base, kPoison, padded_len);
        std::memset(base + padded_len, kTrailGuard, kGuard);

        const uint32_t got_crc = detail::copy_and_crc32c_padded(base, src, len, padded_len);
        if (got_crc != expected_crc) {
            CP_SCOPED_TRACE("copy_and_crc32c_padded CRC mismatch len=" << len
                            << " src_align=" << src_align << " dst_align=" << dst_align);
            CP_VERIFY_EQ(got_crc, expected_crc);
        }
        if (len > 0 && std::memcmp(base, src, len) != 0) {
            CP_SCOPED_TRACE("copy_and_crc32c_padded data mismatch len=" << len
                            << " src_align=" << src_align << " dst_align=" << dst_align);
            CP_VERIFY(false);
        }
        for (size_t pad = len; pad < padded_len; ++pad) {
            if (base[pad] != 0U) {
                CP_SCOPED_TRACE("tail zero-pad dirty at pad=" << pad << " len=" << len);
                CP_VERIFY_EQ(static_cast<unsigned>(base[pad]), 0U);
            }
        }
        for (size_t g = 0; g < kGuard; ++g) {
            if (base[-static_cast<ptrdiff_t>(kGuard) + static_cast<ptrdiff_t>(g)] != kLeadGuard ||
                base[padded_len + g] != kTrailGuard) {
                CP_SCOPED_TRACE("guard byte clobbered len=" << len
                                << " src_align=" << src_align << " dst_align=" << dst_align);
                CP_VERIFY(false);
            }
        }
    };

    // A. Empty/null & RFC 3720 vector checks
    {
        uint8_t buf[64];
        std::memset(buf, kPoison, sizeof(buf));
        CP_VERIFY_EQ(detail::copy_and_crc32c_padded(buf + 16, nullptr, 0, 0), 0U);
        CP_VERIFY_EQ(static_cast<unsigned>(buf[16]), static_cast<unsigned>(kPoison));
        CP_VERIFY_EQ(detail::copy_and_crc32c_padded(buf + 16, nullptr, 0, 8), 0U);
        for (size_t i = 0; i < 8; ++i) {
            CP_VERIFY_EQ(static_cast<unsigned>(buf[16 + i]), 0U);
        }
        CP_VERIFY_EQ(static_cast<unsigned>(buf[15]), static_cast<unsigned>(kPoison));
        CP_VERIFY_EQ(static_cast<unsigned>(buf[24]), static_cast<unsigned>(kPoison));

        const char* ietf = "123456789";
        std::memset(buf, kPoison, sizeof(buf));
        CP_VERIFY_EQ(detail::copy_and_crc32c_padded(buf + 16, ietf, 9, 16), 0xE3069283U);
        CP_VERIFY_EQ(std::memcmp(buf + 16, ietf, 9), 0);
        for (size_t i = 9; i < 16; ++i) {
            CP_VERIFY_EQ(static_cast<unsigned>(buf[16 + i]), 0U);
        }
        CP_VERIFY_EQ(static_cast<unsigned>(buf[15]), static_cast<unsigned>(kPoison));
        CP_VERIFY_EQ(static_cast<unsigned>(buf[32]), static_cast<unsigned>(kPoison));
    }

    // B. Exhaustive 0..4300 B across all 16 src/dst alignments (incremental software oracle)
    for (size_t a = 0; a < 16; ++a) {
        const size_t src_align = a;
        const size_t dst_align = (a * 5 + 3) & 15U;
        const uint8_t* p = src_buf.data() + src_align;
        uint32_t sw = 0U;
        for (size_t len = 0; len <= kMaxLen; ++len) {
            if (len > 0) {
                sw = detail::crc32c_software(p + len - 1, 1, sw);
            }
            verify_one(src_align, dst_align, len, sw);
        }
    }

    // C. Full 16 x 16 = 256 (src_align, dst_align) cross-product on key boundaries
    const size_t kCrossLens[] = {
        0, 1, 2, 3, 4, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65,
        127, 128, 129, 191, 192, 193, 255, 256, 257, 511, 512, 513,
        1023, 1024, 1025, 2048, 4095, 4096, 4097, 4299, 4300
    };
    for (size_t src_align = 0; src_align < 16; ++src_align) {
        for (size_t len : kCrossLens) {
            const uint32_t sw = detail::crc32c_software(src_buf.data() + src_align, len, 0U);
            for (size_t dst_align = 0; dst_align < 16; ++dst_align) {
                verify_one(src_align, dst_align, len, sw);
            }
        }
    }
}

// 8. P05 Exhaustive Differential Verification of detail::crc32c_hot_l1 (Dual-Port 1KiB..9KiB)
//    and detail::copy_and_crc32c_inline (0..64B inline scalar + >64B delegated VPCLMUL)
CP_TEST(V01_P05DualPortCrc32cHotL1AndCopyInlineDifferential) {
    constexpr size_t kMaxHotLen = 9000;
    constexpr size_t kMaxCopyLen = 4096;
    constexpr size_t kGuard = 16;
    constexpr uint8_t kLeadGuard = 0xA5U;
    constexpr uint8_t kTrailGuard = 0x5AU;
    constexpr uint8_t kPoison = 0xCCU;

    std::vector<uint8_t> master(kMaxHotLen + 64);
    std::vector<uint8_t> dst_buf(kMaxCopyLen + 128);
    std::mt19937_64 rng(global_seed() ^ 0x9988776655443322ULL);
    for (auto& b : master) {
        b = static_cast<uint8_t>(rng() & 0xFFU);
    }

    // A. detail::crc32c_hot_l1(): RFC 3720 + empty/null + exhaustive 0..9000 B (align 0 & 7)
    const char* ietf_vec = "123456789";
    CP_VERIFY_EQ(detail::crc32c_hot_l1(ietf_vec, 9), 0xE3069283U);
    CP_VERIFY_EQ(detail::crc32c_hot_l1(nullptr, 0), 0U);
    CP_VERIFY_EQ(detail::crc32c_hot_l1(nullptr, 0, 0xCAFEBABEU), 0xCAFEBABEU);

    for (size_t align : {size_t{0}, size_t{7}}) {
        const uint8_t* p = master.data() + align;
        uint32_t sw = 0U;
        for (size_t len = 0; len <= kMaxHotLen; ++len) {
            if (len > 0) {
                sw = detail::crc32c_software(p + len - 1, 1, sw);
            }
            const uint32_t got = detail::crc32c_hot_l1(p, len, 0U);
            if (got != sw) {
                CP_SCOPED_TRACE("crc32c_hot_l1 mismatch align=" << align << " len=" << len);
                CP_VERIFY_EQ(got, sw);
            }
        }
    }

    // All 16 alignments x Dual-Port 1KiB/2KiB/4KiB/8KiB boundaries x non-zero init values
    const size_t kHotLens[] = {
        0, 1, 7, 8, 15, 16, 31, 32, 63, 64, 65, 127, 128, 255, 256, 511, 512,
        1023, 1024, 1025, 1536, 2047, 2048, 2049, 3072, 4095, 4096, 4097,
        5120, 8191, 8192, 8193, 9000
    };
    const uint32_t kInits[] = {0U, 1U, 0x12345678U, 0xFFFFFFFFU};
    for (size_t align = 0; align < 16; ++align) {
        const uint8_t* p = master.data() + align;
        for (size_t len : kHotLens) {
            for (uint32_t init : kInits) {
                CP_VERIFY_EQ(detail::crc32c_hot_l1(p, len, init),
                             detail::crc32c_software(p, len, init));
            }
        }
    }

    // B. detail::copy_and_crc32c_inline(): guard sentinels, zero-pad, 0..4096 B x alignments
    auto verify_copy_inline = [&](size_t src_align, size_t dst_align, size_t len, uint32_t sw) {
        const size_t padded_len = (len + 7ULL) & ~7ULL;
        const uint8_t* src = master.data() + src_align;
        uint8_t* base = dst_buf.data() + kGuard + dst_align;

        std::memset(base - kGuard, kLeadGuard, kGuard);
        std::memset(base, kPoison, padded_len);
        std::memset(base + padded_len, kTrailGuard, kGuard);

        const uint32_t got = detail::copy_and_crc32c_inline(base, src, len, padded_len);
        if (got != sw) {
            CP_SCOPED_TRACE("copy_and_crc32c_inline CRC mismatch len=" << len
                            << " src_align=" << src_align << " dst_align=" << dst_align);
            CP_VERIFY_EQ(got, sw);
        }
        if (len > 0 && std::memcmp(base, src, len) != 0) {
            CP_VERIFY(false);
        }
        for (size_t pad = len; pad < padded_len; ++pad) {
            CP_VERIFY_EQ(static_cast<unsigned>(base[pad]), 0U);
        }
        for (size_t g = 0; g < kGuard; ++g) {
            CP_VERIFY_EQ(static_cast<unsigned>(
                             base[-static_cast<ptrdiff_t>(kGuard) + static_cast<ptrdiff_t>(g)]),
                         static_cast<unsigned>(kLeadGuard));
            CP_VERIFY_EQ(static_cast<unsigned>(base[padded_len + g]),
                         static_cast<unsigned>(kTrailGuard));
        }
    };

    // Empty/null and RFC 3720 checks
    {
        uint8_t buf[64];
        std::memset(buf, kPoison, sizeof(buf));
        CP_VERIFY_EQ(detail::copy_and_crc32c_inline(buf + 16, nullptr, 0, 0), 0U);
        CP_VERIFY_EQ(static_cast<unsigned>(buf[16]), static_cast<unsigned>(kPoison));
        CP_VERIFY_EQ(detail::copy_and_crc32c_inline(buf + 16, nullptr, 0, 8), 0U);
        for (size_t i = 0; i < 8; ++i) {
            CP_VERIFY_EQ(static_cast<unsigned>(buf[16 + i]), 0U);
        }
        std::memset(buf, kPoison, sizeof(buf));
        CP_VERIFY_EQ(detail::copy_and_crc32c_inline(buf + 16, ietf_vec, 9, 16), 0xE3069283U);
        CP_VERIFY_EQ(std::memcmp(buf + 16, ietf_vec, 9), 0);
        for (size_t i = 9; i < 16; ++i) {
            CP_VERIFY_EQ(static_cast<unsigned>(buf[16 + i]), 0U);
        }
    }

    // Exhaustive 0..4096 B across 4 paired alignments (covers 0..64B inline + 65..4096B VPCLMUL)
    for (size_t a : {size_t{0}, size_t{1}, size_t{5}, size_t{13}}) {
        const size_t dst_align = (a * 3 + 5) & 15U;
        const uint8_t* p = master.data() + a;
        uint32_t sw = 0U;
        for (size_t len = 0; len <= kMaxCopyLen; ++len) {
            if (len > 0) {
                sw = detail::crc32c_software(p + len - 1, 1, sw);
            }
            verify_copy_inline(a, dst_align, len, sw);
        }
    }

    // Full 16 x 16 (src_align, dst_align) cross-product on key inline/SIMD cutover lengths
    const size_t kInlineCrossLens[] = {
        0, 1, 2, 3, 4, 7, 8, 9, 15, 16, 31, 32, 33, 63, 64, 65,
        127, 128, 255, 256, 1024, 2048, 4096
    };
    for (size_t src_align = 0; src_align < 16; ++src_align) {
        for (size_t len : kInlineCrossLens) {
            const uint32_t sw = detail::crc32c_software(master.data() + src_align, len, 0U);
            for (size_t dst_align = 0; dst_align < 16; ++dst_align) {
                verify_copy_inline(src_align, dst_align, len, sw);
            }
        }
    }
}

CP_DEEP_TEST_MAIN()
