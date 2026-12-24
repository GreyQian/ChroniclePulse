#include "chroniclepulse/chroniclepulse.hpp"
#include "core/record_format.hpp"
#include "framework/test_framework.hpp"

#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace chroniclepulse;
using namespace chroniclepulse::test;

#if CHRONICLEPULSE_ENABLE_FAULT_INJECTION

namespace {

void wait_for_signal_file(const std::filesystem::path& sig_path, int timeout_ms = 5000) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!std::filesystem::exists(sig_path)) {
        if (std::chrono::steady_clock::now() > deadline) {
            throw TestFailure("timed out waiting for fault worker signal: " + sig_path.string());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

void run_x01a_case(const std::string& fault_name, bool live_takeover) {
    TempDir root("x01a_" + fault_name);
    auto qdir = root.path() / "q";
    auto sig = root.path() / "ready.sig";

    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 4096;
    cfg.index_spacing = 8;

    // Seed initial prefix [0..4]
    {
        auto q = Queue::open(qdir, cfg);
        CP_REQUIRE_OK(q);
        auto app = q.value().create_appender();
        CP_REQUIRE_OK(app);
        for (Sequence i = 0; i < 5; ++i) {
            CP_REQUIRE_OK(app.value().append("prefix-" + std::to_string(i)));
        }
    }

    std::optional<Queue> supervisor_q;
    std::optional<Tailer> supervisor_tailer;
    if (live_takeover) {
        cfg.open_mode = OpenMode::OpenExisting;
        auto q = Queue::open(qdir, cfg);
        CP_REQUIRE_OK(q);
        supervisor_q.emplace(std::move(q.value()));
        auto t = supervisor_q->subscribe(SubscribeOptions::Anonymous(StartPosition::AtSequence(5)));
        CP_REQUIRE_OK(t);
        supervisor_tailer.emplace(std::move(t.value()));
    }

    auto child = spawn_exec(
        CP_X01_FAULT_WORKER_PATH,
        {"pause_at_fault", qdir.string(), std::to_string(cfg.segment_size),
         sig.string(), fault_name, "256"});

    wait_for_signal_file(sig);

    // While victim is paused BEFORE commit point, live reader MUST see NoData!
    if (live_takeover) {
        CP_REQUIRE_ERR(supervisor_tailer->poll(), ErrorCode::NoData);
    }

    // Kill victim abruptly with SIGKILL while holding write_mutex!
    child.kill_sigkill();
    CP_REQUIRE_EQ(child.wait_exit(), 128 + SIGKILL);

    if (live_takeover) {
        // Still invisible after SIGKILL!
        CP_REQUIRE_ERR(supervisor_tailer->poll(), ErrorCode::NoData);

        // Survivor takes over write_mutex (EOWNERDEAD), recovers tail, and writes seq=5!
        auto app = supervisor_q->create_appender();
        CP_REQUIRE_OK(app);
        auto s5 = app.value().append("recovered-5");
        CP_REQUIRE_OK(s5);
        CP_REQUIRE_EQ(s5.value(), 5ULL);
        CP_REQUIRE(supervisor_q->metrics().lock_recoveries >= 1);

        auto v5 = supervisor_tailer->poll();
        CP_REQUIRE_OK(v5);
        CP_REQUIRE_EQ(v5.value().sequence(), 5ULL);
        CP_REQUIRE_EQ(v5.value().payload_as_string(), "recovered-5");
        v5.value().advance();
        CP_REQUIRE_ERR(supervisor_tailer->poll(), ErrorCode::NoData);
    } else {
        // Cold-start recovery: no live participant existed during crash.
        cfg.open_mode = OpenMode::OpenExisting;
        auto q = Queue::open(qdir, cfg);
        CP_REQUIRE_OK(q);
        CP_REQUIRE_EQ(q.value().tail_sequence(), 5ULL);

        auto app = q.value().create_appender();
        CP_REQUIRE_OK(app);
        auto s5 = app.value().append("cold-recovered-5");
        CP_REQUIRE_OK(s5);
        CP_REQUIRE_EQ(s5.value(), 5ULL);
    }
}

void run_x01c_post_commit_case(const std::string& fault_name, bool live_takeover) {
    TempDir root("x01c_" + fault_name);
    auto qdir = root.path() / "q";
    auto sig = root.path() / "ready.sig";

    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 4096;
    cfg.index_spacing = 8;

    {
        auto q = Queue::open(qdir, cfg);
        CP_REQUIRE_OK(q);
        auto app = q.value().create_appender();
        CP_REQUIRE_OK(app);
        for (Sequence i = 0; i < 3; ++i) {
            CP_REQUIRE_OK(app.value().append("prefix-" + std::to_string(i)));
        }
    }

    std::optional<Queue> supervisor_q;
    std::optional<Tailer> supervisor_tailer;
    if (live_takeover) {
        cfg.open_mode = OpenMode::OpenExisting;
        auto q = Queue::open(qdir, cfg);
        CP_REQUIRE_OK(q);
        supervisor_q.emplace(std::move(q.value()));
        auto t = supervisor_q->subscribe(SubscribeOptions::Anonymous(StartPosition::AtSequence(3)));
        CP_REQUIRE_OK(t);
        supervisor_tailer.emplace(std::move(t.value()));
    }

    auto child = spawn_exec(
        CP_X01_FAULT_WORKER_PATH,
        {"pause_at_fault", qdir.string(), std::to_string(cfg.segment_size),
         sig.string(), fault_name, "128"});

    wait_for_signal_file(sig);

    // Since state_word was ALREADY release-published, live reader sees seq=3 immediately!
    if (live_takeover) {
        auto v3 = supervisor_tailer->poll();
        CP_REQUIRE_OK(v3);
        CP_REQUIRE_EQ(v3.value().sequence(), 3ULL);
        CP_REQUIRE_EQ(v3.value().size(), 128ULL);
        v3.value().advance();
    }

    child.kill_sigkill();
    CP_REQUIRE_EQ(child.wait_exit(), 128 + SIGKILL);

    if (live_takeover) {
        // Survivor recovers EOWNERDEAD: MUST NOT overwrite seq=3! Next append gets seq=4!
        auto app = supervisor_q->create_appender();
        CP_REQUIRE_OK(app);
        auto s4 = app.value().append("after-committed-3");
        CP_REQUIRE_OK(s4);
        CP_REQUIRE_EQ(s4.value(), 4ULL);
        CP_REQUIRE_EQ(supervisor_q->tail_sequence(), 5ULL);

        auto v4 = supervisor_tailer->poll();
        CP_REQUIRE_OK(v4);
        CP_REQUIRE_EQ(v4.value().sequence(), 4ULL);
        CP_REQUIRE_EQ(v4.value().payload_as_string(), "after-committed-3");
        v4.value().advance();
    } else {
        cfg.open_mode = OpenMode::OpenExisting;
        auto q = Queue::open(qdir, cfg);
        CP_REQUIRE_OK(q);
        // Committed seq=3 MUST be preserved exactly once!
        CP_REQUIRE_EQ(q.value().tail_sequence(), 4ULL);

        auto app = q.value().create_appender();
        CP_REQUIRE_OK(app);
        auto s4 = app.value().append("cold-after-3");
        CP_REQUIRE_OK(s4);
        CP_REQUIRE_EQ(s4.value(), 4ULL);
    }
}

}  // namespace

CP_TEST(X01a_LiveAndColdRecovery_PreCommitSigkill) {
    for (const char* fp : {"WriteStart", "WriteHalfPayload", "WriteBeforeCommit"}) {
        run_x01a_case(fp, true);
        run_x01a_case(fp, false);
    }
}

CP_TEST(X01b_LiveAndColdRecovery_GhostSlotReuseAfterSigkill) {
    for (bool live : {true, false}) {
        TempDir root("x01b_kill");
        auto qdir = root.path() / "q";
        auto sig = root.path() / "ready.sig";

        QueueConfig cfg;
        cfg.segment_size = 65536;
        cfg.max_message_size = 4096;
        cfg.index_spacing = 8;

        {
            auto q = Queue::open(qdir, cfg);
            CP_REQUIRE_OK(q);
            auto app = q.value().create_appender();
            CP_REQUIRE_OK(app);
            CP_REQUIRE_OK(app.value().append("base-0"));
        }

        std::optional<Queue> live_q;
        if (live) {
            cfg.open_mode = OpenMode::OpenExisting;
            auto q = Queue::open(qdir, cfg);
            CP_REQUIRE_OK(q);
            live_q.emplace(std::move(q.value()));
        }

        // Child reserves 256B at seq=1, plants forged Committed seq=2 header at payload+8, dies via SIGKILL!
        auto child = spawn_exec(
            CP_X01_FAULT_WORKER_PATH,
            {"reserve_ghost_and_kill", qdir.string(), std::to_string(cfg.segment_size),
             sig.string(), "2"});
        CP_REQUIRE_EQ(child.wait_exit(), 128 + SIGKILL);
        CP_REQUIRE(std::filesystem::exists(sig));

        if (!live) {
            cfg.open_mode = OpenMode::OpenExisting;
            auto q = Queue::open(qdir, cfg);
            CP_REQUIRE_OK(q);
            live_q.emplace(std::move(q.value()));
        }

        auto app = live_q->create_appender();
        CP_REQUIRE_OK(app);
        auto s1 = app.value().append("SHORT123");  // 8 bytes -> next_offset lands directly on forged header!
        CP_REQUIRE_OK(s1);
        CP_REQUIRE_EQ(s1.value(), 1ULL);

        auto t = live_q->subscribe();
        CP_REQUIRE_OK(t);
        auto v0 = t.value().poll();
        CP_REQUIRE_OK(v0);
        CP_REQUIRE_EQ(v0.value().payload_as_string(), "base-0");
        v0.value().advance();

        auto v1 = t.value().poll();
        CP_REQUIRE_OK(v1);
        CP_REQUIRE_EQ(v1.value().payload_as_string(), "SHORT123");
        v1.value().advance();

        // ZERO ghost record!
        CP_REQUIRE_ERR(t.value().poll(), ErrorCode::NoData);
        live_q.reset();

        // Reopen cold-start and verify STILL zero ghost record!
        cfg.open_mode = OpenMode::OpenExisting;
        auto q2 = Queue::open(qdir, cfg);
        CP_REQUIRE_OK(q2);
        CP_REQUIRE_EQ(q2.value().tail_sequence(), 2ULL);
    }
}

CP_TEST(X01c_PostCommitSigkill_DoubleRecoveryCrash_And_UnrecoverableStop) {
    run_x01c_post_commit_case("WriteAfterCommitBeforeHint", true);
    run_x01c_post_commit_case("WriteAfterCommitBeforeHint", false);
    run_x01c_post_commit_case("WriteAfterHintBeforeReturn", true);
    run_x01c_post_commit_case("WriteAfterHintBeforeReturn", false);

    // Double crash: Victim 1 dies after commit before hint; Victim 2 dies MID-RECOVERY -> Survivor 3 recovers!
    {
        TempDir root("x01c_double_crash");
        auto qdir = root.path() / "q";
        auto sig1 = root.path() / "sig1";
        auto sig2 = root.path() / "sig2";

        QueueConfig cfg;
        cfg.segment_size = 65536;
        cfg.max_message_size = 4096;
        cfg.index_spacing = 8;

        auto q_res = Queue::open(qdir, cfg);
        CP_REQUIRE_OK(q_res);
        auto& q = q_res.value();
        {
            auto app = q.create_appender();
            CP_REQUIRE_OK(app);
            CP_REQUIRE_OK(app.value().append("rec-0"));
        }

        // Victim 1 commits seq=1 then dies via SIGKILL before updating hint!
        auto v1 = spawn_exec(
            CP_X01_FAULT_WORKER_PATH,
            {"self_kill_at_fault", qdir.string(), std::to_string(cfg.segment_size),
             sig1.string(), "WriteAfterCommitBeforeHint", "64"});
        CP_REQUIRE_EQ(v1.wait_exit(), 128 + SIGKILL);

        // Victim 2 attempts append -> gets EOWNERDEAD -> dies via SIGKILL at RecoveryMidRepair!
        auto v2 = spawn_exec(
            CP_X01_FAULT_WORKER_PATH,
            {"self_kill_at_fault", qdir.string(), std::to_string(cfg.segment_size),
             sig2.string(), "RecoveryMidRepair", "64"});
        CP_REQUIRE_EQ(v2.wait_exit(), 128 + SIGKILL);
        CP_REQUIRE(std::filesystem::exists(sig2));

        // Survivor 3 MUST still get EOWNERDEAD, recover seq=1, and commit seq=2 cleanly!
        auto app = q.create_appender();
        CP_REQUIRE_OK(app);
        auto s2 = app.value().append("survivor-2");
        CP_REQUIRE_OK(s2);
        CP_REQUIRE_EQ(s2.value(), 2ULL);
        CP_REQUIRE_EQ(q.tail_sequence(), 3ULL);
    }

    // Unrecoverable corruption during EOWNERDEAD recovery -> MUST refuse further writes!
    {
        TempDir root("x01c_unrecoverable");
        auto qdir = root.path() / "q";
        auto sig = root.path() / "sig";

        QueueConfig cfg;
        cfg.segment_size = 65536;
        cfg.max_message_size = 4096;
        cfg.index_spacing = 8;

        auto q_res = Queue::open(qdir, cfg);
        CP_REQUIRE_OK(q_res);
        auto& q = q_res.value();
        {
            auto app = q.create_appender();
            CP_REQUIRE_OK(app);
            CP_REQUIRE_OK(app.value().append("rec-0"));
        }

        // Victim commits seq=1 and dies before updating hint (so recovery MUST validate seq=1!).
        auto v1 = spawn_exec(
            CP_X01_FAULT_WORKER_PATH,
            {"self_kill_at_fault", qdir.string(), std::to_string(cfg.segment_size),
             sig.string(), "WriteAfterCommitBeforeHint", "64"});
        CP_REQUIRE_EQ(v1.wait_exit(), 128 + SIGKILL);

        // Corrupt seq=1's payload on disk before recovery runs!
        // rec-0 is 5 bytes -> padded 8 -> total 40 B. seq=1 starts at 4096 + 40 = 4136, payload at 4168.
        auto seg0 = qdir / "segments" / "seg_0000000000.cpq";
        int fd = ::open(seg0.c_str(), O_RDWR | O_CLOEXEC);
        CP_REQUIRE(fd >= 0);
        uint8_t b = 0;
        CP_REQUIRE(::pread(fd, &b, 1, static_cast<off_t>(kSegmentHeaderSize + 40 + 32)) == 1);
        b ^= 0xFFU;
        CP_REQUIRE(::pwrite(fd, &b, 1, static_cast<off_t>(kSegmentHeaderSize + 40 + 32)) == 1);
        ::close(fd);

        auto app = q.create_appender();
        CP_REQUIRE_OK(app);
        // First writer detects corruption and does NOT call pthread_mutex_consistent!
        CP_REQUIRE_ERR(app.value().append("must-fail-1"), ErrorCode::CorruptedData);
        // Subsequent writer MUST also be blocked from writing!
        auto r2 = app.value().append("must-fail-2");
        CP_REQUIRE(!r2.ok());
        CP_REQUIRE(r2.error_code() == ErrorCode::CorruptedData ||
                   r2.error_code() == ErrorCode::LockUnrecoverable);
    }
}

CP_TEST(X01d_SegmentRollSigkill_AllFourRollPoints) {
    // 64 KiB segment: 61 records * (32 + 968) = 61000 B of 61408 usable.
    // Record 61 (968 B) triggers segment roll from seg 0 to seg 1!
    for (const char* fp_cstr : {"RollAfterCandidateCreated",
                                "RollAfterRenameBeforeSeal",
                                "RollAfterSealBeforeHint",
                                "RollAfterFirstRecordInNewSeg"}) {
        const std::string fp(fp_cstr);
        for (bool live : {true, false}) {
            TempDir root("x01d_" + fp);
            auto qdir = root.path() / "q";
            auto sig = root.path() / "sig";

            QueueConfig cfg;
            cfg.segment_size = 65536;
            cfg.max_message_size = 4096;
            cfg.index_spacing = 8;

            {
                auto q = Queue::open(qdir, cfg);
                CP_REQUIRE_OK(q);
                auto app = q.value().create_appender();
                CP_REQUIRE_OK(app);
                std::string body(968, 'A');
                for (Sequence i = 0; i < 61; ++i) {
                    CP_REQUIRE_OK(app.value().append(body));
                }
            }

            std::optional<Queue> live_q;
            std::optional<Tailer> live_t;
            if (live) {
                cfg.open_mode = OpenMode::OpenExisting;
                auto q = Queue::open(qdir, cfg);
                CP_REQUIRE_OK(q);
                live_q.emplace(std::move(q.value()));
                auto t = live_q->subscribe(SubscribeOptions::Anonymous(StartPosition::AtSequence(61)));
                CP_REQUIRE_OK(t);
                live_t.emplace(std::move(t.value()));
            }

            auto child = spawn_exec(
                CP_X01_FAULT_WORKER_PATH,
                {"self_kill_at_fault", qdir.string(), std::to_string(cfg.segment_size),
                 sig.string(), fp, "968"});
            CP_REQUIRE_EQ(child.wait_exit(), 128 + SIGKILL);
            CP_REQUIRE(std::filesystem::exists(sig));

            if (live && fp != "RollAfterFirstRecordInNewSeg") {
                // Before record 61 commits, live reader sees NoData (even if orphan seg_1 exists!)
                CP_REQUIRE_ERR(live_t->poll(), ErrorCode::NoData);
            }

            if (!live) {
                cfg.open_mode = OpenMode::OpenExisting;
                auto q = Queue::open(qdir, cfg);
                CP_REQUIRE_OK(q);
                live_q.emplace(std::move(q.value()));
            }

            auto app = live_q->create_appender();
            CP_REQUIRE_OK(app);
            std::string body_next(968, 'B');
            auto s_next = app.value().append(body_next);
            CP_REQUIRE_OK(s_next);

            const Sequence expected_next = (fp == "RollAfterFirstRecordInNewSeg") ? 62ULL : 61ULL;
            CP_REQUIRE_EQ(s_next.value(), expected_next);
            CP_REQUIRE_EQ(live_q->tail_sequence(), expected_next + 1);

            // Verify complete contiguous replay 0 .. expected_next across seg 0 -> seg 1!
            auto t_all = live_q->subscribe();
            CP_REQUIRE_OK(t_all);
            for (Sequence i = 0; i <= expected_next; ++i) {
                auto v = t_all.value().poll();
                CP_REQUIRE_OK(v);
                CP_REQUIRE_EQ(v.value().sequence(), i);
                CP_REQUIRE_EQ(v.value().segment_id(), (i < 61) ? 0ULL : 1ULL);
                v.value().advance();
            }
            CP_REQUIRE_ERR(t_all.value().poll(), ErrorCode::NoData);
        }
    }
}

#else
CP_TEST(X01_SkippedWhenFaultInjectionDisabled) {
    CP_REQUIRE(true);
}
#endif

CP_TEST_MAIN()
