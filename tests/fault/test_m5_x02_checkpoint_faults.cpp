#include "chroniclepulse/chroniclepulse.hpp"
#include "core/record_format.hpp"
#include "framework/test_framework.hpp"
#include "storage/filesystem.hpp"

#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <thread>
#include <unistd.h>

using namespace chroniclepulse;
using namespace chroniclepulse::test;

namespace {

void wait_signal(const std::filesystem::path& p, int timeout_ms = 5000) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!std::filesystem::exists(p)) {
        if (std::chrono::steady_clock::now() > deadline) {
            throw TestFailure("timed out waiting for x02 worker signal: " + p.string());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

void seed_queue(const std::filesystem::path& qdir, size_t count) {
    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 2048;
    cfg.index_spacing = 8;
    auto q = Queue::open(qdir, cfg);
    CP_REQUIRE_OK(q);
    auto app = q.value().create_appender();
    CP_REQUIRE_OK(app);
    for (size_t i = 0; i < count; ++i) {
        CP_REQUIRE_OK(app.value().append("item-" + std::to_string(i)));
    }
    // Initialize named subscription "consumer1" at checkpoint=2
    auto sub = q.value().subscribe(SubscribeOptions::Named("consumer1", StartPosition::Earliest()));
    CP_REQUIRE_OK(sub);
    for (int i = 0; i < 2; ++i) {
        auto v = sub.value().poll();
        CP_REQUIRE_OK(v);
        v.value().advance();
    }
    CP_REQUIRE_OK(sub.value().checkpoint());
}

}  // namespace

CP_TEST(X02_CrossProcessSameNameExclusivityAndSigkillTakeover) {
    TempDir root("x02_exclusive");
    auto qdir = root.path() / "q";
    auto sig = root.path() / "hold.sig";
    seed_queue(qdir, 20);

    // Child 1 acquires named subscription "consumer1" and holds lock
    auto holder = spawn_exec(
        CP_X02_CKPT_WORKER_PATH,
        {"hold_lock_until_killed", qdir.string(), "consumer1", sig.string(), "0"});
    wait_signal(sig);

    // Child 2 tries to acquire the SAME name -> MUST fail with SubscriptionBusy (exit code 42)!
    auto contender = spawn_exec(
        CP_X02_CKPT_WORKER_PATH,
        {"crash_before_advance", qdir.string(), "consumer1", "", "0"});
    CP_REQUIRE_EQ(contender.wait_exit(), 42);

    // Kill Child 1 with SIGKILL -> OS releases flock -> parent immediately acquires "consumer1"!
    holder.kill_sigkill();
    CP_REQUIRE_EQ(holder.wait_exit(), 128 + SIGKILL);

    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 2048;
    cfg.index_spacing = 8;
    cfg.open_mode = OpenMode::OpenExisting;
    auto q = Queue::open(qdir, cfg);
    CP_REQUIRE_OK(q);
    auto sub = q.value().subscribe(SubscribeOptions::Named("consumer1"));
    CP_REQUIRE_OK(sub);
    CP_REQUIRE_EQ(sub.value().next_sequence(), 2ULL);
}

CP_TEST(X02_ReaderCrashWindows_BeforeAdvance_BeforeCkpt_And_AfterCkptOk) {
    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 2048;
    cfg.index_spacing = 8;
    cfg.open_mode = OpenMode::OpenExisting;

    // 1. Crash BEFORE advance -> resumes at 2
    {
        TempDir root("x02_before_adv");
        auto qdir = root.path() / "q";
        auto sig = root.path() / "s";
        seed_queue(qdir, 20);

        auto c = spawn_exec(CP_X02_CKPT_WORKER_PATH,
                            {"crash_before_advance", qdir.string(), "consumer1", sig.string(), "0"});
        CP_REQUIRE_EQ(c.wait_exit(), 128 + SIGKILL);
        CP_REQUIRE(std::filesystem::exists(sig));

        auto q = Queue::open(qdir, cfg);
        CP_REQUIRE_OK(q);
        auto sub = q.value().subscribe(SubscribeOptions::Named("consumer1"));
        CP_REQUIRE_OK(sub);
        CP_REQUIRE_EQ(sub.value().next_sequence(), 2ULL);
    }

    // 2. Crash AFTER advance(3 records: 2,3,4 -> mem=5) BEFORE checkpoint() -> resumes at 2 (at-least-once!)
    {
        TempDir root("x02_before_ckpt");
        auto qdir = root.path() / "q";
        auto sig = root.path() / "s";
        seed_queue(qdir, 20);

        auto c = spawn_exec(CP_X02_CKPT_WORKER_PATH,
                            {"crash_after_advance_before_ckpt", qdir.string(), "consumer1",
                             sig.string(), "3"});
        CP_REQUIRE_EQ(c.wait_exit(), 128 + SIGKILL);
        CP_REQUIRE(std::filesystem::exists(sig));

        auto q = Queue::open(qdir, cfg);
        CP_REQUIRE_OK(q);
        auto sub = q.value().subscribe(SubscribeOptions::Named("consumer1"));
        CP_REQUIRE_OK(sub);
        // Must replay from 2 — ZERO skipped records!
        CP_REQUIRE_EQ(sub.value().next_sequence(), 2ULL);
    }

    // 3. Crash AFTER checkpoint() returns Ok (advanced 3 -> saved=5) -> MUST resume strictly at 5!
    {
        TempDir root("x02_after_ckpt_ok");
        auto qdir = root.path() / "q";
        auto sig = root.path() / "s";
        seed_queue(qdir, 20);

        auto c = spawn_exec(CP_X02_CKPT_WORKER_PATH,
                            {"crash_after_ckpt_ok", qdir.string(), "consumer1",
                             sig.string(), "3"});
        CP_REQUIRE_EQ(c.wait_exit(), 128 + SIGKILL);
        CP_REQUIRE(std::filesystem::exists(sig));

        auto q = Queue::open(qdir, cfg);
        CP_REQUIRE_OK(q);
        auto sub = q.value().subscribe(SubscribeOptions::Named("consumer1"));
        CP_REQUIRE_OK(sub);
        CP_REQUIRE_EQ(sub.value().next_sequence(), 5ULL);
    }
}

#if CHRONICLEPULSE_ENABLE_FAULT_INJECTION
CP_TEST(X02_CheckpointAtomicReplaceCrashWindows_PartialWrite_BeforeRename_AfterRename) {
    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 2048;
    cfg.index_spacing = 8;
    cfg.open_mode = OpenMode::OpenExisting;

    // 1. Crash during temp file partial write -> old checkpoint (2) intact, stray .tmp cleaned!
    {
        TempDir root("x02_partial");
        auto qdir = root.path() / "q";
        auto sig = root.path() / "s";
        seed_queue(qdir, 20);

        auto c = spawn_exec(CP_X02_CKPT_WORKER_PATH,
                            {"crash_partial_write", qdir.string(), "consumer1", sig.string(), "4"});
        CP_REQUIRE_EQ(c.wait_exit(), 128 + SIGKILL);
        CP_REQUIRE(std::filesystem::exists(sig));

        auto q = Queue::open(qdir, cfg);
        CP_REQUIRE_OK(q);
        auto sub = q.value().subscribe(SubscribeOptions::Named("consumer1"));
        CP_REQUIRE_OK(sub);
        CP_REQUIRE_EQ(sub.value().next_sequence(), 2ULL);

        // Verify stray .tmp file was cleaned up!
        for (const auto& entry : std::filesystem::directory_iterator(qdir / "subscriptions")) {
            CP_REQUIRE(entry.path().filename().string().find(".tmp.") == std::string::npos);
        }
    }

    // 2. Crash right BEFORE rename -> old checkpoint (2) intact!
    {
        TempDir root("x02_before_rename");
        auto qdir = root.path() / "q";
        auto sig = root.path() / "s";
        seed_queue(qdir, 20);

        auto c = spawn_exec(CP_X02_CKPT_WORKER_PATH,
                            {"crash_before_rename", qdir.string(), "consumer1", sig.string(), "4"});
        CP_REQUIRE_EQ(c.wait_exit(), 128 + SIGKILL);
        CP_REQUIRE(std::filesystem::exists(sig));

        auto q = Queue::open(qdir, cfg);
        CP_REQUIRE_OK(q);
        auto sub = q.value().subscribe(SubscribeOptions::Named("consumer1"));
        CP_REQUIRE_OK(sub);
        CP_REQUIRE_EQ(sub.value().next_sequence(), 2ULL);
    }

    // 3. Crash right AFTER rename BEFORE dir fsync -> legal result is complete old (2) OR complete new (6)!
    {
        TempDir root("x02_after_rename");
        auto qdir = root.path() / "q";
        auto sig = root.path() / "s";
        seed_queue(qdir, 20);

        auto c = spawn_exec(CP_X02_CKPT_WORKER_PATH,
                            {"crash_after_rename", qdir.string(), "consumer1", sig.string(), "4"});
        CP_REQUIRE_EQ(c.wait_exit(), 128 + SIGKILL);
        CP_REQUIRE(std::filesystem::exists(sig));

        auto q = Queue::open(qdir, cfg);
        CP_REQUIRE_OK(q);
        auto sub = q.value().subscribe(SubscribeOptions::Named("consumer1"));
        CP_REQUIRE_OK(sub);
        Sequence seq = sub.value().next_sequence();
        CP_REQUIRE(seq == 2ULL || seq == 6ULL);
        // Under running Linux OS, rename already took effect -> expect 6!
        CP_REQUIRE_EQ(seq, 6ULL);
    }
}
#endif

CP_TEST(X02_CorruptedCheckpoint_WrongQueueId_And_BeyondTailRejection) {
    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 2048;
    cfg.index_spacing = 8;
    cfg.open_mode = OpenMode::OpenExisting;

    // 1. Corrupt checkpoint bytes (CRC failure & truncation) -> CorruptedCheckpoint (NEVER reset to 0!)
    {
        TempDir root("x02_corrupt_ckpt");
        auto qdir = root.path() / "q";
        seed_queue(qdir, 10);

        auto ckpt_path = qdir / "subscriptions" / "consumer1.ckpt";
        int fd = ::open(ckpt_path.c_str(), O_RDWR | O_CLOEXEC);
        CP_REQUIRE(fd >= 0);
        uint8_t b = 0;
        CP_REQUIRE(::pread(fd, &b, 1, 32) == 1);
        b ^= 0x55U;
        CP_REQUIRE(::pwrite(fd, &b, 1, 32) == 1);
        ::close(fd);

        auto q = Queue::open(qdir, cfg);
        CP_REQUIRE_OK(q);
        CP_REQUIRE_ERR(q.value().subscribe(SubscribeOptions::Named("consumer1")),
                       ErrorCode::CorruptedCheckpoint);

        // Truncate to half size -> also CorruptedCheckpoint
        CP_REQUIRE(::truncate(ckpt_path.c_str(), 40) == 0);
        CP_REQUIRE_ERR(q.value().subscribe(SubscribeOptions::Named("consumer1")),
                       ErrorCode::CorruptedCheckpoint);
    }

    // 2. Wrong queue_id (checkpoint copied from another queue / queue recreated) -> QueueIdMismatch!
    {
        TempDir root("x02_wrong_qid");
        auto qdir1 = root.path() / "q1";
        auto qdir2 = root.path() / "q2";
        seed_queue(qdir1, 10);
        seed_queue(qdir2, 10);

        std::filesystem::copy_file(qdir1 / "subscriptions" / "consumer1.ckpt",
                                   qdir2 / "subscriptions" / "consumer1.ckpt",
                                   std::filesystem::copy_options::overwrite_existing);

        auto q2 = Queue::open(qdir2, cfg);
        CP_REQUIRE_OK(q2);
        CP_REQUIRE_ERR(q2.value().subscribe(SubscribeOptions::Named("consumer1")),
                       ErrorCode::QueueIdMismatch);
    }

    // 3. Valid CRC checkpoint pointing BEYOND queue tail -> OutOfRange!
    {
        TempDir root("x02_beyond_tail");
        auto qdir = root.path() / "q";
        seed_queue(qdir, 10);

        auto ckpt_path = qdir / "subscriptions" / "consumer1.ckpt";
        int fd = ::open(ckpt_path.c_str(), O_RDWR | O_CLOEXEC);
        CP_REQUIRE(fd >= 0);
        detail::CheckpointFile ckpt{};
        CP_REQUIRE(::pread(fd, &ckpt, sizeof(ckpt), 0) == static_cast<ssize_t>(sizeof(ckpt)));
        ckpt.next_sequence = 999;  // Far beyond tail=10!
        ckpt.crc32c = detail::compute_checkpoint_crc(ckpt);
        CP_REQUIRE(::pwrite(fd, &ckpt, sizeof(ckpt), 0) == static_cast<ssize_t>(sizeof(ckpt)));
        ::close(fd);

        auto q = Queue::open(qdir, cfg);
        CP_REQUIRE_OK(q);
        CP_REQUIRE_ERR(q.value().subscribe(SubscribeOptions::Named("consumer1")),
                       ErrorCode::OutOfRange);
    }
}

CP_TEST_MAIN()
