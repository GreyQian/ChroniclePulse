#include "chroniclepulse/chroniclepulse.hpp"
#include "core/record_format.hpp"
#include "framework/test_framework.hpp"
#include "recovery/fault_injection.hpp"
#include "storage/filesystem.hpp"

#include <atomic>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <sys/resource.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace chroniclepulse;
using namespace chroniclepulse::test;

namespace {

std::vector<std::byte> make_msg(Sequence id, size_t len) {
    std::vector<std::byte> buf(len);
    for (size_t i = 0; i < len; ++i) {
        buf[i] = static_cast<std::byte>(((id * 131ULL) + i * 17ULL + 7ULL) & 0xFFU);
    }
    return buf;
}

std::vector<std::vector<std::byte>> read_all_from(Tailer& tailer, Sequence start_seq) {
    std::vector<std::vector<std::byte>> out;
    Sequence expected = start_seq;
    while (true) {
        auto v = tailer.poll();
        if (v.error_code() == ErrorCode::NoData) {
            break;
        }
        CP_REQUIRE_OK(v);
        CP_REQUIRE_EQ(v.value().sequence(), expected);
        std::vector<std::byte> copy(v.value().payload().begin(), v.value().payload().end());
        out.push_back(std::move(copy));
        v.value().advance();
        ++expected;
    }
    return out;
}

}  // namespace

CP_TEST(F03_ExactFitAndOffByOneSegmentBoundaries) {
    // 64 KiB segment = 65536 B. Header = 4096 B. Seal reserve = 32 B. Usable = 61408 B.
    // 61408 = 1535 * 40 + 8.
    // Let's write 61 records of 968 B payload (each record_size = 32 + 968 = 1000 B -> 61000 B).
    // Remaining usable space = 61408 - 61000 = 408 B.
    // Test A (EXACT FIT): write 376 B payload -> record_size = 32 + 376 = 408 B -> fits EXACTLY in seg 0!
    // Next 0-byte record (32 B) MUST roll to seg 1!
    {
        TempDir dir("f03_exact_fit");
        QueueConfig cfg;
        cfg.segment_size = 65536;
        cfg.max_message_size = 4096;
        cfg.index_spacing = 8;

        auto q_res = Queue::open(dir.path(), cfg);
        CP_REQUIRE_OK(q_res);
        auto app_res = q_res.value().create_appender();
        CP_REQUIRE_OK(app_res);
        auto tail_res = q_res.value().subscribe();
        CP_REQUIRE_OK(tail_res);

        for (Sequence i = 0; i < 61; ++i) {
            auto s = app_res.value().append(make_msg(i, 968));
            CP_REQUIRE_OK(s);
            CP_REQUIRE_EQ(s.value(), i);
        }
        // Exact-fit record (seq 61): still in segment 0!
        CP_REQUIRE_OK(app_res.value().append(make_msg(61, 376)));
        CP_REQUIRE_EQ(count_segment_files(dir.path()), 1ULL);
#if CHRONICLEPULSE_ENABLE_METRICS
        CP_REQUIRE_EQ(q_res.value().metrics().segment_rolls, 0ULL);
#endif

        // Next empty record (seq 62): triggers roll to segment 1!
        CP_REQUIRE_OK(app_res.value().append(ByteSpan{}));
        CP_REQUIRE_EQ(count_segment_files(dir.path()), 2ULL);
#if CHRONICLEPULSE_ENABLE_METRICS
        CP_REQUIRE_EQ(q_res.value().metrics().segment_rolls, 1ULL);
#endif

        // Verify exact segment IDs seen by reader
        for (Sequence i = 0; i < 63; ++i) {
            auto v = tail_res.value().poll();
            CP_REQUIRE_OK(v);
            CP_REQUIRE_EQ(v.value().sequence(), i);
            CP_REQUIRE_EQ(v.value().segment_id(), (i <= 61) ? 0ULL : 1ULL);
            v.value().advance();
        }
        CP_REQUIRE_ERR(tail_res.value().poll(), ErrorCode::NoData);
    }

    // Test B (OFF BY 1 BYTE): remaining usable = 408 B; 377 B payload -> aligned 384 -> total 416 B!
    // Must roll to segment 1 IMMEDIATELY for seq 61!
    {
        TempDir dir("f03_off_by_one");
        QueueConfig cfg;
        cfg.segment_size = 65536;
        cfg.max_message_size = 4096;
        cfg.index_spacing = 8;

        auto q_res = Queue::open(dir.path(), cfg);
        CP_REQUIRE_OK(q_res);
        auto app_res = q_res.value().create_appender();
        CP_REQUIRE_OK(app_res);
        auto tail_res = q_res.value().subscribe();
        CP_REQUIRE_OK(tail_res);

        for (Sequence i = 0; i < 61; ++i) {
            CP_REQUIRE_OK(app_res.value().append(make_msg(i, 968)));
        }
        CP_REQUIRE_EQ(count_segment_files(dir.path()), 1ULL);
#if CHRONICLEPULSE_ENABLE_METRICS
        CP_REQUIRE_EQ(q_res.value().metrics().segment_rolls, 0ULL);
#endif

        // Off-by-1-byte record (377 B) does NOT fit in remaining 408 B -> rolls to seg 1!
        CP_REQUIRE_OK(app_res.value().append(make_msg(61, 377)));
        CP_REQUIRE_EQ(count_segment_files(dir.path()), 2ULL);
#if CHRONICLEPULSE_ENABLE_METRICS
        CP_REQUIRE_EQ(q_res.value().metrics().segment_rolls, 1ULL);
#endif

        for (Sequence i = 0; i < 62; ++i) {
            auto v = tail_res.value().poll();
            CP_REQUIRE_OK(v);
            CP_REQUIRE_EQ(v.value().sequence(), i);
            CP_REQUIRE_EQ(v.value().segment_id(), (i <= 60) ? 0ULL : 1ULL);
            v.value().advance();
        }
        CP_REQUIRE_ERR(tail_res.value().poll(), ErrorCode::NoData);
    }
}

CP_TEST(F03_MultiSegmentSeekReplayIndexFallbackAndRebuild) {
    TempDir dir("f03_multi_segment");
    QueueConfig cfg;
    cfg.segment_size = 65536;     // 64 KiB
    cfg.max_message_size = 2048;
    cfg.index_spacing = 8;        // Frequent anchors for thorough anchor/neighbor testing

    std::vector<std::vector<std::byte>> expected;
    std::vector<SegmentId> expected_seg;
    constexpr Sequence kTotal = 600;  // ~5+ segments with variable payloads

    {
        auto q_res = Queue::open(dir.path(), cfg);
        CP_REQUIRE_OK(q_res);
        auto& q = q_res.value();
        auto app_res = q.create_appender();
        CP_REQUIRE_OK(app_res);

        std::mt19937_64 rng(global_seed());
        for (Sequence i = 0; i < kTotal; ++i) {
            size_t len = (i % 17 == 0) ? 0 : static_cast<size_t>(1 + (rng() % 900));
            auto payload = make_msg(i, len);
            auto s = app_res.value().append(ByteSpan(payload));
            CP_REQUIRE_OK(s);
            CP_REQUIRE_EQ(s.value(), i);
            expected.push_back(std::move(payload));
        }

        // Must have rolled across at least 3 segments!
        CP_REQUIRE(count_segment_files(dir.path()) >= 4ULL);
#if CHRONICLEPULSE_ENABLE_METRICS
        CP_REQUIRE(q.metrics().segment_rolls >= 3);
#endif

        // Full sequential read from Earliest -> collect segment IDs
        auto t_res = q.subscribe(SubscribeOptions::Anonymous(StartPosition::Earliest()));
        CP_REQUIRE_OK(t_res);
        auto& tailer = t_res.value();
        for (Sequence i = 0; i < kTotal; ++i) {
            auto v = tailer.poll();
            CP_REQUIRE_OK(v);
            CP_REQUIRE_EQ(v.value().sequence(), i);
            CP_REQUIRE_EQ(v.value().size(), expected[i].size());
            if (!expected[i].empty()) {
                CP_REQUIRE_EQ(std::memcmp(v.value().payload().data(), expected[i].data(),
                                          expected[i].size()),
                              0);
            }
            expected_seg.push_back(v.value().segment_id());
            v.value().advance();
        }
        CP_REQUIRE_ERR(tailer.poll(), ErrorCode::NoData);

        // Identify exact segment start sequences for boundary seek tests
        std::vector<Sequence> seek_points = {0, 1, 7, 8, 9, 15, 16, 17, kTotal - 1};
        for (Sequence i = 1; i < kTotal; ++i) {
            if (expected_seg[i] != expected_seg[i - 1]) {
                seek_points.push_back(i - 1);
                seek_points.push_back(i);
                if (i + 1 < kTotal) seek_points.push_back(i + 1);
            }
        }

        // Test seek() to every boundary, anchor, anchor-1, anchor+1, segment start, and end!
        for (Sequence target : seek_points) {
            CP_REQUIRE_OK(tailer.seek(target));
            CP_REQUIRE_EQ(tailer.next_sequence(), target);
            auto v = tailer.poll();
            CP_REQUIRE_OK(v);
            CP_REQUIRE_EQ(v.value().sequence(), target);
            CP_REQUIRE_EQ(v.value().segment_id(), expected_seg[target]);
            CP_REQUIRE_EQ(v.value().size(), expected[target].size());
            if (!expected[target].empty()) {
                CP_REQUIRE_EQ(std::memcmp(v.value().payload().data(), expected[target].data(),
                                          expected[target].size()),
                              0);
            }
            v.value().advance();
        }
#if CHRONICLEPULSE_ENABLE_METRICS
        CP_REQUIRE(q.metrics().index_hits > 0);
#endif

        // Out-of-range seek MUST fail with OutOfRange AND leave cursor unchanged!
        CP_REQUIRE_OK(tailer.seek(42));
        CP_REQUIRE_ERR(tailer.seek(kTotal + 1), ErrorCode::OutOfRange);
        CP_REQUIRE_EQ(tailer.next_sequence(), 42ULL);

        // Seek to exact tail (kTotal) is valid -> poll returns NoData -> append new -> poll reads it!
        CP_REQUIRE_OK(tailer.seek_to_end());
        CP_REQUIRE_EQ(tailer.next_sequence(), kTotal);
        CP_REQUIRE_ERR(tailer.poll(), ErrorCode::NoData);

        auto extra = make_msg(kTotal, 123);
        CP_REQUIRE_OK(app_res.value().append(ByteSpan(extra)));
        expected.push_back(extra);

        auto v_new = tailer.poll();
        CP_REQUIRE_OK(v_new);
        CP_REQUIRE_EQ(v_new.value().sequence(), kTotal);
        CP_REQUIRE_EQ(v_new.value().size(), extra.size());
        CP_REQUIRE_EQ(std::memcmp(v_new.value().payload().data(), extra.data(), extra.size()), 0);
        v_new.value().advance();

        // Subscribe at Latest -> only sees records committed AFTER subscribe!
        auto late_res = q.subscribe(SubscribeOptions::Anonymous(StartPosition::Latest()));
        CP_REQUIRE_OK(late_res);
        CP_REQUIRE_EQ(late_res.value().next_sequence(), kTotal + 1);
        CP_REQUIRE_ERR(late_res.value().poll(), ErrorCode::NoData);

        auto extra2 = make_msg(kTotal + 1, 55);
        CP_REQUIRE_OK(app_res.value().append(ByteSpan(extra2)));
        expected.push_back(extra2);

        auto v_late = late_res.value().poll();
        CP_REQUIRE_OK(v_late);
        CP_REQUIRE_EQ(v_late.value().sequence(), kTotal + 1);
        v_late.value().advance();
    }

    // Reopen AFTER deleting ALL sparse index files -> verify byte-for-byte identical seek & replay!
    for (const auto& entry : std::filesystem::directory_iterator(dir.path() / "indexes")) {
        std::filesystem::remove(entry.path());
    }
    {
        cfg.open_mode = OpenMode::OpenExisting;
        auto q_res = Queue::open(dir.path(), cfg);
        CP_REQUIRE_OK(q_res);
        auto& q = q_res.value();
        CP_REQUIRE_EQ(q.tail_sequence(), expected.size());

        auto t_res = q.subscribe(SubscribeOptions::Anonymous(StartPosition::AtSequence(250)));
        CP_REQUIRE_OK(t_res);
#if CHRONICLEPULSE_ENABLE_METRICS
        CP_REQUIRE(q.metrics().index_fallbacks > 0);
#endif
        auto replayed = read_all_from(t_res.value(), 250);
        CP_REQUIRE_EQ(replayed.size(), expected.size() - 250);
        for (size_t i = 0; i < replayed.size(); ++i) {
            CP_REQUIRE(replayed[i] == expected[250 + i]);
        }

        // Now rebuild all indexes -> verify index_hits increment and replay stays byte-identical!
        CP_REQUIRE_OK(q.rebuild_all_indexes());
#if CHRONICLEPULSE_ENABLE_METRICS
        uint64_t hits_before = q.metrics().index_hits;
#endif
        CP_REQUIRE_OK(t_res.value().seek(321));
#if CHRONICLEPULSE_ENABLE_METRICS
        CP_REQUIRE(q.metrics().index_hits > hits_before);
#endif
        auto replayed2 = read_all_from(t_res.value(), 321);
        CP_REQUIRE_EQ(replayed2.size(), expected.size() - 321);
        for (size_t i = 0; i < replayed2.size(); ++i) {
            CP_REQUIRE(replayed2[i] == expected[321 + i]);
        }
    }
}

CP_TEST(F03_ConcurrentSubscribeLatestLandsOnLegalBoundary) {
    TempDir dir("f03_concurrent_latest");
    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 1024;

    auto q_res = Queue::open(dir.path(), cfg);
    CP_REQUIRE_OK(q_res);
    auto& q = q_res.value();

    constexpr Sequence kCount = 2000;
    std::atomic<Sequence> published{0};
    std::thread writer([&]() {
        auto app = q.create_appender();
        CP_REQUIRE_OK(app);
        for (Sequence i = 0; i < kCount; ++i) {
            auto payload = make_msg(i, 64 + (i % 200));
            auto s = app.value().append(ByteSpan(payload));
            CP_REQUIRE_OK(s);
            published.store(s.value() + 1, std::memory_order_release);
        }
    });

    // Repeatedly subscribe(Latest) concurrently while writer appends and rolls segments!
    for (int iter = 0; iter < 30; ++iter) {
        Sequence low = published.load(std::memory_order_acquire);
        auto t = q.subscribe(SubscribeOptions::Anonymous(StartPosition::Latest()));
        CP_REQUIRE_OK(t);
        Sequence cut = t.value().next_sequence();
        Sequence high = q.tail_sequence();
        CP_REQUIRE(cut >= low);
        CP_REQUIRE(cut <= high + 16);  // cut can be slightly ahead of relaxed low, bounded by live tail
        std::this_thread::yield();
    }

    writer.join();
    CP_REQUIRE_EQ(q.tail_sequence(), kCount);
}

CP_TEST(X03_CorruptedIndexCorruptedPayloadCorruptedLengthMissingSegmentOrphans) {
    TempDir dir("x03_corruption");
    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 1024;
    cfg.index_spacing = 4;

    std::vector<std::vector<std::byte>> expected;
    {
        auto q_res = Queue::open(dir.path(), cfg);
        CP_REQUIRE_OK(q_res);
        auto app = q_res.value().create_appender();
        CP_REQUIRE_OK(app);
        for (Sequence i = 0; i < 300; ++i) {
            auto p = make_msg(i, 500);
            CP_REQUIRE_OK(app.value().append(ByteSpan(p)));
            expected.push_back(std::move(p));
        }
        CP_REQUIRE(count_segment_files(dir.path()) >= 3ULL);
#if CHRONICLEPULSE_ENABLE_METRICS
        CP_REQUIRE(q_res.value().metrics().segment_rolls >= 2);
#endif
    }

    // 1. Plant orphan candidate & higher segment beyond tail -> reopen MUST ignore & clean them!
    {
        auto orphan_cand = dir.path() / "segments" / "cand_99999_1.tmp";
        auto orphan_seg = dir.path() / "segments" / "seg_0000000099.cpq";
        {
            int fd1 = ::open(orphan_cand.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
            CP_REQUIRE(fd1 >= 0);
            ::close(fd1);
            int fd2 = ::open(orphan_seg.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
            CP_REQUIRE(fd2 >= 0);
            ::close(fd2);
        }

        cfg.open_mode = OpenMode::OpenExisting;
        auto q_res = Queue::open(dir.path(), cfg);
        CP_REQUIRE_OK(q_res);
        CP_REQUIRE_EQ(q_res.value().tail_sequence(), expected.size());
        CP_REQUIRE(!std::filesystem::exists(orphan_cand));
        CP_REQUIRE(!std::filesystem::exists(orphan_seg));
    }

    // 2. Corrupt sparse index entries (point anchor to mid-payload garbage!) -> fallback works cleanly!
    {
        auto idx0 = dir.path() / "indexes" / "seg_0000000000.idx";
        int fd = ::open(idx0.c_str(), O_RDWR | O_CLOEXEC);
        CP_REQUIRE(fd >= 0);
        // Point anchor 1 to garbage offset 4112 (middle of record 0 payload)
        detail::SparseIndexEntry bad_entry{4, 4112};
        CP_REQUIRE(::pwrite(fd, &bad_entry, sizeof(bad_entry),
                            static_cast<off_t>(sizeof(detail::SparseIndexHeader) + sizeof(bad_entry))) ==
                   static_cast<ssize_t>(sizeof(bad_entry)));
        ::close(fd);

        auto q_res = Queue::open(dir.path(), cfg);
        CP_REQUIRE_OK(q_res);
        auto t = q_res.value().subscribe(SubscribeOptions::Anonymous(StartPosition::AtSequence(5)));
        CP_REQUIRE_OK(t);
        auto v = t.value().poll();
        CP_REQUIRE_OK(v);
        CP_REQUIRE_EQ(v.value().sequence(), 5ULL);
        CP_REQUIRE_EQ(std::memcmp(v.value().payload().data(), expected[5].data(), expected[5].size()), 0);
        v.value().advance();
        CP_REQUIRE_OK(q_res.value().rebuild_index(0));
    }

    // 3. Copy queue for destructive corruption tests so original stays clean for each sub-case:
    auto copy_queue_to = [&](const std::filesystem::path& dst) {
        std::filesystem::copy(dir.path(), dst, std::filesystem::copy_options::recursive);
        std::filesystem::remove_all(dst / "runtime");
        std::filesystem::remove_all(dst / "locks");
    };

    // 3a. Bit-flip committed payload -> MUST return CorruptedData (never silently skip)!
    {
        TempDir cdir("x03_bad_payload");
        copy_queue_to(cdir.path());
        auto seg0 = cdir.path() / "segments" / "seg_0000000000.cpq";
        int fd = ::open(seg0.c_str(), O_RDWR | O_CLOEXEC);
        CP_REQUIRE(fd >= 0);
        uint8_t byte = 0;
        const off_t payload_off = static_cast<off_t>(kSegmentHeaderSize + kRecordHeaderSize + 10);
        CP_REQUIRE(::pread(fd, &byte, 1, payload_off) == 1);
        byte ^= 0xFFU;
        CP_REQUIRE(::pwrite(fd, &byte, 1, payload_off) == 1);
        ::close(fd);

        // Cold-start RW open must reject corrupted committed record!
        CP_REQUIRE_ERR(Queue::open(cdir.path(), cfg), ErrorCode::CorruptedData);

        // ReadOnly open succeeds on header, but polling record 0 MUST return CorruptedData!
        QueueConfig ro = cfg;
        ro.open_mode = OpenMode::ReadOnly;
        auto q_ro = Queue::open(cdir.path(), ro);
        CP_REQUIRE_OK(q_ro);
        auto t_ro = q_ro.value().subscribe();
        CP_REQUIRE_OK(t_ro);
        CP_REQUIRE_ERR(t_ro.value().poll(), ErrorCode::CorruptedData);
    }

    // 3b. Overflowing record length in header -> MUST return CorruptedData with ZERO OOB access!
    {
        TempDir cdir("x03_bad_length");
        copy_queue_to(cdir.path());
        auto seg0 = cdir.path() / "segments" / "seg_0000000000.cpq";
        int fd = ::open(seg0.c_str(), O_RDWR | O_CLOEXEC);
        CP_REQUIRE(fd >= 0);
        uint64_t malicious_word =
            detail::make_state_word(detail::RecordState::Committed,
                                    detail::kRecordFlagHasCrc32c, 0x0000FFFFFFFFFFFFULL);
        CP_REQUIRE(::pwrite(fd, &malicious_word, 8, static_cast<off_t>(kSegmentHeaderSize)) == 8);
        ::close(fd);

        CP_REQUIRE_ERR(Queue::open(cdir.path(), cfg), ErrorCode::CorruptedData);
        QueueConfig ro = cfg;
        ro.open_mode = OpenMode::ReadOnly;
        auto q_ro = Queue::open(cdir.path(), ro);
        CP_REQUIRE_OK(q_ro);
        auto t_ro = q_ro.value().subscribe();
        CP_REQUIRE_OK(t_ro);
        CP_REQUIRE_ERR(t_ro.value().poll(), ErrorCode::CorruptedData);
    }

    // 3c. Missing middle segment (broken segment chain) -> MUST return MissingSegment!
    {
        TempDir cdir("x03_missing_seg");
        copy_queue_to(cdir.path());
        std::filesystem::remove(cdir.path() / "segments" / "seg_0000000001.cpq");
        CP_REQUIRE_ERR(Queue::open(cdir.path(), cfg), ErrorCode::MissingSegment);
    }
}

CP_TEST(X03_PreallocFailureNoSpaceAndRecoveryAfterSpaceRestored) {
    TempDir dir("x03_nospace");
    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 2048;

    auto q_res = Queue::open(dir.path(), cfg);
    CP_REQUIRE_OK(q_res);
    auto& q = q_res.value();
    auto app_res = q.create_appender();
    CP_REQUIRE_OK(app_res);
    auto& app = app_res.value();

    // Fill segment 0 almost completely (60 records * 1000 B = 60000 B of 61408 usable)
    std::vector<std::vector<std::byte>> committed;
    for (Sequence i = 0; i < 60; ++i) {
        auto p = make_msg(i, 968);
        CP_REQUIRE_OK(app.append(ByteSpan(p)));
        committed.push_back(std::move(p));
    }
    // One more 968 B fits (61000 B). Next 1000 B will trigger roll to seg 1!
    {
        auto p = make_msg(60, 968);
        CP_REQUIRE_OK(app.append(ByteSpan(p)));
        committed.push_back(std::move(p));
    }

    auto msg61 = make_msg(61, 968);
#if CHRONICLEPULSE_ENABLE_FAULT_INJECTION
    // 1. Deterministic ENOSPC injection on preallocation of seg 1!
    fault::set_fault_handler(fault::FaultPoint::StoragePreallocFailNoSpace, []() -> Status {
        return Status::Error(ErrorCode::NoSpace, "simulated ENOSPC on segment roll", ENOSPC);
    });

    CP_REQUIRE_ERR(app.append(ByteSpan(msg61)), ErrorCode::NoSpace);
    // Existing prefix MUST be completely preserved and sequence NOT advanced!
    CP_REQUIRE_EQ(q.tail_sequence(), 61ULL);

    // Clear ENOSPC -> recovery continues cleanly at seq 61 and rolls to seg 1!
    fault::clear_all_fault_handlers();
#endif
    auto s61 = app.append(ByteSpan(msg61));
    CP_REQUIRE_OK(s61);
    CP_REQUIRE_EQ(s61.value(), 61ULL);
    committed.push_back(std::move(msg61));
    CP_REQUIRE_EQ(count_segment_files(dir.path()), 2ULL);
#if CHRONICLEPULSE_ENABLE_METRICS
    CP_REQUIRE_EQ(q.metrics().segment_rolls, 1ULL);
#endif

    // 2. Real Linux kernel RLIMIT_FSIZE limit test (triggers real EFBIG on fallocate in seg 2!)
    // Fill seg 1 completely (61 records total: seq 61..121 => 61000 B of 61408 B usable):
    for (Sequence i = 62; i < 122; ++i) {
        auto p = make_msg(i, 968);
        CP_REQUIRE_OK(app.append(ByteSpan(p)));
        committed.push_back(std::move(p));
    }
    CP_REQUIRE_EQ(count_segment_files(dir.path()), 2ULL);
#if CHRONICLEPULSE_ENABLE_METRICS
    CP_REQUIRE_EQ(q.metrics().segment_rolls, 1ULL);
#endif

    // Spawn a child? No, we can test RLIMIT_FSIZE in a forked child so parent's rlimit stays unlimited!
    // Wait: even simpler, lower soft RLIMIT_FSIZE to 32768 (< 65536 segment size), ignore SIGXFSZ,
    // verify fallocate returns real EFBIG -> ErrorCode::NoSpace, then restore soft limit to hard limit!
    struct rlimit orig_rl{};
    CP_REQUIRE_EQ(::getrlimit(RLIMIT_FSIZE, &orig_rl), 0);
    auto prev_sig = ::signal(SIGXFSZ, SIG_IGN);

    struct rlimit small_rl = orig_rl;
    small_rl.rlim_cur = 32768;  // Smaller than 65536 segment_size!
    CP_REQUIRE_EQ(::setrlimit(RLIMIT_FSIZE, &small_rl), 0);

    auto blocked_msg = make_msg(122, 968);
    CP_REQUIRE_ERR(app.append(ByteSpan(blocked_msg)), ErrorCode::NoSpace);
    CP_REQUIRE_EQ(q.tail_sequence(), 122ULL);

    // Restore soft limit and signal handler!
    CP_REQUIRE_EQ(::setrlimit(RLIMIT_FSIZE, &orig_rl), 0);
    ::signal(SIGXFSZ, prev_sig);

    // Space restored -> append succeeds cleanly at seq 122!
    auto s122 = app.append(ByteSpan(blocked_msg));
    CP_REQUIRE_OK(s122);
    CP_REQUIRE_EQ(s122.value(), 122ULL);
    committed.push_back(std::move(blocked_msg));

    // Verify every single committed message 0..122 is intact!
    auto t = q.subscribe();
    CP_REQUIRE_OK(t);
    auto all = read_all_from(t.value(), 0);
    CP_REQUIRE_EQ(all.size(), committed.size());
    for (size_t i = 0; i < committed.size(); ++i) {
        CP_REQUIRE(all[i] == committed[i]);
    }
}

CP_TEST_MAIN()
