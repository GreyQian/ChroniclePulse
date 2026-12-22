#include "chroniclepulse/chroniclepulse.hpp"
#include "core/record_format.hpp"
#include "framework/test_framework.hpp"
#include "recovery/fault_injection.hpp"
#include "storage/crc32c.hpp"

#include <atomic>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace chroniclepulse;
using namespace chroniclepulse::test;

namespace {

std::vector<std::byte> make_pattern(size_t len, uint8_t seed) {
    std::vector<std::byte> out(len);
    for (size_t i = 0; i < len; ++i) {
        out[i] = static_cast<std::byte>((seed + i * 31U) & 0xFFU);
    }
    return out;
}

}  // namespace

CP_TEST(M2_RecordFormatGeometryAndOverflowChecks) {
    uint64_t padded = 0;
    uint64_t total = 0;
    CP_REQUIRE(detail::record_total_size_checked(0, padded, total));
    CP_REQUIRE_EQ(padded, 0ULL);
    CP_REQUIRE_EQ(total, 32ULL);

    CP_REQUIRE(detail::record_total_size_checked(1, padded, total));
    CP_REQUIRE_EQ(padded, 8ULL);
    CP_REQUIRE_EQ(total, 40ULL);

    CP_REQUIRE(detail::record_total_size_checked(8, padded, total));
    CP_REQUIRE_EQ(padded, 8ULL);
    CP_REQUIRE_EQ(total, 40ULL);

    CP_REQUIRE(detail::record_total_size_checked(9, padded, total));
    CP_REQUIRE_EQ(padded, 16ULL);
    CP_REQUIRE_EQ(total, 48ULL);

    // Overflow checks
    CP_REQUIRE(!detail::record_total_size_checked(std::numeric_limits<uint64_t>::max(), padded, total));
    CP_REQUIRE(!detail::record_total_size_checked(detail::kLengthMask + 1, padded, total));

    // Geometry checks: 64 KiB segment = 65536 bytes.
    // Max payload that fits with 4096 header + 32 rec header + 32 seal = 65536 - 4160 = 61376.
    CP_REQUIRE(detail::validate_queue_geometry(65536, 61376, 64));
    CP_REQUIRE(!detail::validate_queue_geometry(65536, 61377, 64));
    CP_REQUIRE(!detail::validate_queue_geometry(65536, 61376, 0));    // zero index spacing
    CP_REQUIRE(!detail::validate_queue_geometry(4096, 100, 64));     // below min segment size
    CP_REQUIRE(!detail::validate_queue_geometry(65537, 100, 64));    // unaligned segment size
}

CP_TEST(M2_OpenModeVersionAndConfigValidation) {
    TempDir dir("m2_open_modes");
    QueueConfig cfg;
    cfg.segment_size = 128ULL * 1024ULL;
    cfg.max_message_size = 16ULL * 1024ULL;
    cfg.open_mode = OpenMode::OpenExisting;

    // Opening non-existent queue with OpenExisting must fail cleanly.
    CP_REQUIRE_ERR(Queue::open(dir.path(), cfg), ErrorCode::NotFound);

    // CreateNew succeeds once, fails second time.
    cfg.open_mode = OpenMode::CreateNew;
    {
        auto q_res = Queue::open(dir.path(), cfg);
        CP_REQUIRE_OK(q_res);
    }
    CP_REQUIRE_ERR(Queue::open(dir.path(), cfg), ErrorCode::AlreadyExists);

    // Mismatched segment_size / max_message_size / checksum_mode rejected without modifying queue.
    {
        QueueConfig bad = cfg;
        bad.open_mode = OpenMode::OpenExisting;
        bad.segment_size = 256ULL * 1024ULL;
        CP_REQUIRE_ERR(Queue::open(dir.path(), bad), ErrorCode::ConfigMismatch);

        bad = cfg;
        bad.open_mode = OpenMode::OpenExisting;
        bad.max_message_size = 8ULL * 1024ULL;
        CP_REQUIRE_ERR(Queue::open(dir.path(), bad), ErrorCode::ConfigMismatch);

        bad = cfg;
        bad.open_mode = OpenMode::OpenExisting;
        bad.checksum_mode = ChecksumMode::None;
        CP_REQUIRE_ERR(Queue::open(dir.path(), bad), ErrorCode::ConfigMismatch);
    }

    // ReadOnly opens cleanly and forbids appender() and named subscribe().
    {
        QueueConfig ro = cfg;
        ro.open_mode = OpenMode::ReadOnly;
        auto q_res = Queue::open(dir.path(), ro);
        CP_REQUIRE_OK(q_res);
        CP_REQUIRE(q_res.value().is_read_only());
        CP_REQUIRE_ERR(q_res.value().create_appender(), ErrorCode::PermissionDenied);
        CP_REQUIRE_ERR(q_res.value().subscribe(SubscribeOptions::Named("reader1")),
                       ErrorCode::PermissionDenied);
        auto tail_res = q_res.value().subscribe(SubscribeOptions::Anonymous());
        CP_REQUIRE_OK(tail_res);
        CP_REQUIRE_ERR(tail_res.value().poll(), ErrorCode::NoData);
    }

    // Corrupt format_version in queue.meta -> UnsupportedFormatVersion!
    {
        auto meta_path = dir.path() / "queue.meta";
        int fd = ::open(meta_path.c_str(), O_RDWR | O_CLOEXEC);
        CP_REQUIRE(fd >= 0);
        detail::QueueMetaFile meta{};
        CP_REQUIRE(::pread(fd, &meta, sizeof(meta), 0) == static_cast<ssize_t>(sizeof(meta)));
        meta.format_version = 999;
        meta.header_crc32c = detail::compute_queue_meta_crc(meta);
        CP_REQUIRE(::pwrite(fd, &meta, sizeof(meta), 0) == static_cast<ssize_t>(sizeof(meta)));
        ::close(fd);

        QueueConfig open_cfg = cfg;
        open_cfg.open_mode = OpenMode::OpenExisting;
        CP_REQUIRE_ERR(Queue::open(dir.path(), open_cfg), ErrorCode::UnsupportedFormatVersion);
    }
}

CP_TEST(F02_RecordBoundariesEmptyZeroBytesCrossPageAndMaxLength) {
    TempDir dir("f02_boundaries");
    QueueConfig cfg;
    cfg.segment_size = 1ULL * 1024ULL * 1024ULL;  // 1 MiB
    cfg.max_message_size = 16384;                 // 16 KiB exact max

    auto q_res = Queue::open(dir.path(), cfg);
    CP_REQUIRE_OK(q_res);
    auto& q = q_res.value();

    auto app_res = q.create_appender();
    CP_REQUIRE_OK(app_res);
    auto& app = app_res.value();

    auto tail_res = q.subscribe(SubscribeOptions::Anonymous());
    CP_REQUIRE_OK(tail_res);
    auto& tailer = tail_res.value();

    // Empty queue poll MUST return NoData (distinct from 0-byte record).
    CP_REQUIRE_ERR(tailer.poll(), ErrorCode::NoData);
    CP_REQUIRE(!q.last_sequence().has_value());
    CP_REQUIRE_EQ(q.tail_sequence(), 0ULL);

    // Prepare comprehensive F02 boundary payloads
    std::vector<std::vector<std::byte>> expected;
    expected.push_back({});                                  // 0 bytes (empty payload)
    expected.push_back(make_pattern(1, 1));                  // 1 byte
    expected.push_back(make_pattern(7, 2));                  // align - 1
    expected.push_back(make_pattern(8, 3));                  // align exact
    expected.push_back(make_pattern(9, 4));                  // align + 1
    expected.push_back(make_pattern(15, 5));
    expected.push_back(make_pattern(16, 6));
    expected.push_back(make_pattern(31, 7));
    expected.push_back(make_pattern(32, 8));
    expected.push_back(make_pattern(63, 9));
    expected.push_back(make_pattern(64, 10));
    expected.push_back(make_pattern(4095, 11));              // page - 1
    expected.push_back(make_pattern(4096, 12));              // page exact
    expected.push_back(make_pattern(4097, 13));              // cross-page
    expected.push_back(make_pattern(8192, 14));              // multi-page
    {
        // Embedded zero bytes
        std::vector<std::byte> zeros(64, std::byte{0});
        zeros[0] = std::byte{0x00};
        zeros[17] = std::byte{0xAB};
        zeros[63] = std::byte{0x00};
        expected.push_back(std::move(zeros));
    }
    expected.push_back(make_pattern(cfg.max_message_size, 99));  // Exact max_message_size

    // Write records and inject max_message_size + 1 and simulated huge length in between
    Sequence seq_expected = 0;
    for (size_t i = 0; i < expected.size(); ++i) {
        if (i == 5) {
            // Try max_message_size + 1 -> MUST fail MessageTooLarge and NOT consume a sequence!
            auto too_big = make_pattern(cfg.max_message_size + 1, 77);
            CP_REQUIRE_ERR(app.append(ByteSpan(too_big)), ErrorCode::MessageTooLarge);

            // Simulated length overflow (unaligned giant span metadata without touching memory)
            ByteSpan huge_span(too_big.data(), std::numeric_limits<size_t>::max());
            CP_REQUIRE_ERR(app.append(huge_span), ErrorCode::MessageTooLarge);
            CP_REQUIRE_EQ(q.tail_sequence(), seq_expected);
        }

        auto s_res = app.append(ByteSpan(expected[i]));
        CP_REQUIRE_OK(s_res);
        CP_REQUIRE_EQ(s_res.value(), seq_expected);
        CP_REQUIRE_EQ(app.last_appended_sequence().value(), seq_expected);
        ++seq_expected;
    }

    CP_REQUIRE_EQ(q.tail_sequence(), expected.size());
    CP_REQUIRE_EQ(q.last_sequence().value(), expected.size() - 1);

    // Read every record and verify byte-for-byte + empty record vs NoData + unadvanced reread!
    for (size_t i = 0; i < expected.size(); ++i) {
        // First read WITHOUT advance() -> release view -> verify next poll returns SAME record!
        {
            auto v1 = tailer.poll();
            CP_REQUIRE_OK(v1);
            CP_REQUIRE_EQ(v1.value().sequence(), i);
            CP_REQUIRE_EQ(v1.value().size(), expected[i].size());
            // While view is alive, second poll or seek MUST fail with ActiveView!
            CP_REQUIRE_ERR(tailer.poll(), ErrorCode::ActiveView);
            CP_REQUIRE_ERR(tailer.seek(0), ErrorCode::ActiveView);
        }

        // Second read WITH advance()
        auto v2 = tailer.poll();
        CP_REQUIRE_OK(v2);
        CP_REQUIRE_EQ(v2.value().sequence(), i);
        CP_REQUIRE_EQ(v2.value().size(), expected[i].size());
        if (!expected[i].empty()) {
            CP_REQUIRE_EQ(std::memcmp(v2.value().payload().data(), expected[i].data(),
                                      expected[i].size()),
                          0);
        }
        v2.value().advance();
        CP_REQUIRE_EQ(tailer.next_sequence(), i + 1);
    }

    // After reading all records including empty record, poll MUST return NoData!
    CP_REQUIRE_ERR(tailer.poll(), ErrorCode::NoData);
}

CP_TEST(M2_ReadViewLifetimeSurvivesQueueAndTailerClose) {
    TempDir dir("m2_view_lifetime");
    QueueConfig cfg;
    cfg.segment_size = 128ULL * 1024ULL;
    cfg.max_message_size = 4096;

    ReadView held_view;
    const std::string msg = "pinned-mapping-payload-0123456789";

    {
        auto q_res = Queue::open(dir.path(), cfg);
        CP_REQUIRE_OK(q_res);
        auto app = q_res.value().create_appender();
        CP_REQUIRE_OK(app);
        CP_REQUIRE_OK(app.value().append(msg));

        auto tail = q_res.value().subscribe();
        CP_REQUIRE_OK(tail);
        auto v = tail.value().poll();
        CP_REQUIRE_OK(v);
        held_view = std::move(v.value());
        // Tailer and Queue both go out of scope and close here!
    }

    // ReadView MUST still safely hold the pinned segment mapping (verified by ASan)!
    CP_REQUIRE(held_view.valid());
    CP_REQUIRE_EQ(held_view.sequence(), 0ULL);
    CP_REQUIRE_EQ(held_view.payload_as_string(), msg);
    held_view.advance();
}

CP_TEST(M2_WriteReservationAbortAndAntiGhostX01b) {
    TempDir dir("m2_x01b_antighost");
    QueueConfig cfg;
    cfg.segment_size = 128ULL * 1024ULL;
    cfg.max_message_size = 4096;

    {
        auto q_res = Queue::open(dir.path(), cfg);
        CP_REQUIRE_OK(q_res);
        auto& q = q_res.value();
        auto app_res = q.create_appender();
        CP_REQUIRE_OK(app_res);
        auto& app = app_res.value();
        auto tail_res = q.subscribe();
        CP_REQUIRE_OK(tail_res);
        auto& tailer = tail_res.value();

        // Record 0 committed normally.
        CP_REQUIRE_OK(app.append("first-record"));

        // Reserve a 256-byte record at seq 1, and plant a FORGED VALID COMMITTED RECORD HEADER
        // inside its payload at relative offset 8 (which equals next_offset of an 8-byte record!).
        // Record header is 32 bytes; short payload is 8 bytes -> short record total = 40 bytes.
        // Relative to long record payload start (offset + 32), next_offset is at payload index 8!
        {
            auto rsv_res = app.reserve(256);
            CP_REQUIRE_OK(rsv_res);
            auto& rsv = rsv_res.value();
            CP_REQUIRE_EQ(rsv.sequence(), 1ULL);

            // Re-entrancy must fail with ActiveReservation
            CP_REQUIRE_ERR(app.append("nested"), ErrorCode::ActiveReservation);
            CP_REQUIRE_ERR(app.reserve(16), ErrorCode::ActiveReservation);

            // Reader must NOT see the in-progress reservation!
            {
                auto v0 = tailer.poll();
                CP_REQUIRE_OK(v0);
                CP_REQUIRE_EQ(v0.value().sequence(), 0ULL);
                v0.value().advance();
                CP_REQUIRE_ERR(tailer.poll(), ErrorCode::NoData);
            }

            // Plant a 100% cryptographically valid forged Committed RecordHeader for seq=2!
            const char* ghost_payload = "GHOST!!";
            const size_t ghost_len = 7;
            const uint32_t ghost_pcrc = detail::crc32c(ghost_payload, ghost_len);
            const uint64_t ghost_word =
                detail::make_state_word(detail::RecordState::Committed,
                                        detail::kRecordFlagHasCrc32c, ghost_len);
            detail::RecordHeader forged{};
            forged.state_word = ghost_word;
            forged.sequence = 2;
            forged.payload_crc32c = ghost_pcrc;
            forged.aux = 0;
            forged.header_crc32c = detail::compute_record_header_crc(
                ghost_word, forged.sequence, forged.payload_crc32c, forged.aux);

            std::memset(rsv.buffer().data(), 0, rsv.buffer().size());
            std::memcpy(rsv.buffer().data() + 8, &forged, sizeof(forged));
            std::memcpy(rsv.buffer().data() + 8 + sizeof(forged), ghost_payload, ghost_len);

            // Abort by letting WriteReservation go out of scope (also tests RAII auto-abort!).
        }

        // Also test commit(wrong_size) fails with InvalidLength and aborts cleanly.
        {
            auto rsv_res = app.reserve(16);
            CP_REQUIRE_OK(rsv_res);
            CP_REQUIRE_ERR(rsv_res.value().commit(8), ErrorCode::InvalidLength);
        }

        // Now append an 8-byte record reusing slot seq=1!
        auto s1 = app.append("SHORT123");
        CP_REQUIRE_OK(s1);
        CP_REQUIRE_EQ(s1.value(), 1ULL);

        // Reader MUST see seq=1 ("SHORT123") and then IMMEDIATELY NoData (NO ghost seq=2!).
        auto v1 = tailer.poll();
        CP_REQUIRE_OK(v1);
        CP_REQUIRE_EQ(v1.value().sequence(), 1ULL);
        CP_REQUIRE_EQ(v1.value().payload_as_string(), "SHORT123");
        v1.value().advance();

        CP_REQUIRE_ERR(tailer.poll(), ErrorCode::NoData);
        CP_REQUIRE_EQ(q.tail_sequence(), 2ULL);
    }

    // Reopen queue cold-start and verify NO ghost record exists and next append gets seq=2!
    {
        cfg.open_mode = OpenMode::OpenExisting;
        auto q_res = Queue::open(dir.path(), cfg);
        CP_REQUIRE_OK(q_res);
        CP_REQUIRE_EQ(q_res.value().tail_sequence(), 2ULL);

        auto tail = q_res.value().subscribe();
        CP_REQUIRE_OK(tail);
        for (Sequence i = 0; i < 2; ++i) {
            auto v = tail.value().poll();
            CP_REQUIRE_OK(v);
            CP_REQUIRE_EQ(v.value().sequence(), i);
            v.value().advance();
        }
        CP_REQUIRE_ERR(tail.value().poll(), ErrorCode::NoData);

        auto app = q_res.value().create_appender();
        CP_REQUIRE_OK(app);
        auto s2 = app.value().append("real-seq-2");
        CP_REQUIRE_OK(s2);
        CP_REQUIRE_EQ(s2.value(), 2ULL);
    }
}

#if CHRONICLEPULSE_ENABLE_FAULT_INJECTION
CP_TEST(M2_X01_PublishWindowVisibilityBeforeAndAfterCommit) {
    TempDir dir("m2_x01_window");
    QueueConfig cfg;
    cfg.segment_size = 128ULL * 1024ULL;
    cfg.max_message_size = 4096;

    auto q_res = Queue::open(dir.path(), cfg);
    CP_REQUIRE_OK(q_res);
    auto& q = q_res.value();

    auto app_res = q.create_appender();
    CP_REQUIRE_OK(app_res);
    auto& app = app_res.value();

    auto tail_res = q.subscribe();
    CP_REQUIRE_OK(tail_res);
    auto& tailer = tail_res.value();

    // Commit seq=0 as baseline prefix.
    CP_REQUIRE_OK(app.append("prefix-0"));
    {
        auto v0 = tailer.poll();
        CP_REQUIRE_OK(v0);
        CP_REQUIRE_EQ(v0.value().sequence(), 0ULL);
        v0.value().advance();
    }

    // Helper to pause writer at a specific fault point and verify reader visibility.
    auto run_paused_check = [&](fault::FaultPoint fp,
                                Sequence expected_seq,
                                const std::string& payload,
                                bool expect_visible_while_paused) {
        std::atomic<bool> reached{false};
        std::atomic<bool> release{false};

        fault::clear_all_fault_handlers();
        fault::set_fault_handler(fp, [&]() -> Status {
            reached.store(true, std::memory_order_release);
            while (!release.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            return Status::Ok();
        });

        Result<Sequence> write_res = Status::Error(ErrorCode::IoError);
        std::thread writer([&]() { write_res = app.append(payload); });

        while (!reached.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }

        // Check reader visibility RIGHT AT THE PAUSE POINT!
        if (!expect_visible_while_paused) {
            CP_REQUIRE_ERR(tailer.poll(), ErrorCode::NoData);
        } else {
            auto v = tailer.poll();
            CP_REQUIRE_OK(v);
            CP_REQUIRE_EQ(v.value().sequence(), expected_seq);
            CP_REQUIRE_EQ(v.value().payload_as_string(), payload);
            v.value().advance();
        }

        release.store(true, std::memory_order_release);
        writer.join();
        fault::clear_all_fault_handlers();

        CP_REQUIRE_OK(write_res);
        CP_REQUIRE_EQ(write_res.value(), expected_seq);

        if (!expect_visible_while_paused) {
            auto v = tailer.poll();
            CP_REQUIRE_OK(v);
            CP_REQUIRE_EQ(v.value().sequence(), expected_seq);
            CP_REQUIRE_EQ(v.value().payload_as_string(), payload);
            v.value().advance();
        }
    };

    // Pre-commit pause points: record MUST NOT be visible!
    run_paused_check(fault::FaultPoint::WriteStart, 1, "msg-pause-start-1234", false);
    run_paused_check(fault::FaultPoint::WriteHalfPayload, 2, "msg-pause-half-payload-5678", false);
    run_paused_check(fault::FaultPoint::WriteBeforeCommit, 3, "msg-pause-before-commit-9012", false);

    // Post-commit pause points: record MUST ALREADY be visible even before hint update / return!
    run_paused_check(fault::FaultPoint::WriteAfterCommitBeforeHint, 4, "msg-after-commit-before-hint", true);
    run_paused_check(fault::FaultPoint::WriteAfterHintBeforeReturn, 5, "msg-after-hint-before-return", true);

    // Also test abort on mid-write injected error -> slot resets, subsequent append gets same seq!
    fault::set_fault_handler(fault::FaultPoint::WriteHalfPayload, []() -> Status {
        return Status::Error(ErrorCode::IoError, "injected mid-payload fault");
    });
    CP_REQUIRE_ERR(app.append("aborted-mid-payload"), ErrorCode::IoError);
    fault::clear_all_fault_handlers();

    CP_REQUIRE_ERR(tailer.poll(), ErrorCode::NoData);
    auto s6 = app.append("recovered-seq-6");
    CP_REQUIRE_OK(s6);
    CP_REQUIRE_EQ(s6.value(), 6ULL);
    auto v6 = tailer.poll();
    CP_REQUIRE_OK(v6);
    CP_REQUIRE_EQ(v6.value().sequence(), 6ULL);
    CP_REQUIRE_EQ(v6.value().payload_as_string(), "recovered-seq-6");
    v6.value().advance();
}
#endif

CP_TEST_MAIN()
