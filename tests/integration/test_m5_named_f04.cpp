#include "chroniclepulse/chroniclepulse.hpp"
#include "framework/test_framework.hpp"

#include <cstring>
#include <filesystem>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace chroniclepulse;
using namespace chroniclepulse::test;

CP_TEST(F04_NamedAB_And_AnonymousReplayIndependentProgressAcrossSegments) {
    TempDir dir("f04_named_ab");
    QueueConfig cfg;
    cfg.segment_size = 65536;  // Small segments to span >= 3 segments
    cfg.max_message_size = 2048;
    cfg.index_spacing = 8;

    constexpr Sequence kInitial = 4;
    constexpr Sequence kLater = 300;  // Crosses multiple segments

    {
        auto q_res = Queue::open(dir.path(), cfg);
        CP_REQUIRE_OK(q_res);
        auto& q = q_res.value();
        auto app = q.create_appender();
        CP_REQUIRE_OK(app);
        for (Sequence i = 0; i < kInitial; ++i) {
            CP_REQUIRE_OK(app.value().append("msg-" + std::to_string(i)));
        }

        // Named "A" processes 0, 1 and checkpoints -> saved=2
        auto subA = q.subscribe(SubscribeOptions::Named("A", StartPosition::Earliest()));
        CP_REQUIRE_OK(subA);
        CP_REQUIRE(subA.value().is_named());
        CP_REQUIRE_EQ(subA.value().name(), "A");
        CP_REQUIRE_EQ(subA.value().last_checkpointed_sequence().value(), 0ULL);

        for (Sequence i = 0; i < 2; ++i) {
            auto v = subA.value().poll();
            CP_REQUIRE_OK(v);
            CP_REQUIRE_EQ(v.value().sequence(), i);
            // Active ReadView must block checkpoint()!
            CP_REQUIRE_ERR(subA.value().checkpoint(), ErrorCode::ActiveView);
            v.value().advance();
        }
        // Named tailer cannot seek() directly
        CP_REQUIRE_ERR(subA.value().seek(0), ErrorCode::Unsupported);
        CP_REQUIRE_OK(subA.value().checkpoint());
        CP_REQUIRE_EQ(subA.value().last_checkpointed_sequence().value(), 2ULL);

        // Read seq 2 and advance IN MEMORY ONLY without checkpointing -> closing MUST NOT save 3!
        {
            auto v2 = subA.value().poll();
            CP_REQUIRE_OK(v2);
            CP_REQUIRE_EQ(v2.value().sequence(), 2ULL);
            v2.value().advance();
            CP_REQUIRE_EQ(subA.value().next_sequence(), 3ULL);
            CP_REQUIRE_EQ(subA.value().last_checkpointed_sequence().value(), 2ULL);
        }

        // Named "B" processes 0 and checkpoints -> saved=1
        auto subB = q.subscribe(SubscribeOptions::Named("B", StartPosition::Earliest()));
        CP_REQUIRE_OK(subB);
        {
            auto v0 = subB.value().poll();
            CP_REQUIRE_OK(v0);
            CP_REQUIRE_EQ(v0.value().sequence(), 0ULL);
            v0.value().advance();
            CP_REQUIRE_OK(subB.value().checkpoint());
            CP_REQUIRE_EQ(subB.value().last_checkpointed_sequence().value(), 1ULL);
        }

        // Anonymous reader replays all 0..3 -> must NOT affect "A" or "B", and cannot checkpoint!
        auto anon = q.subscribe(SubscribeOptions::Anonymous(StartPosition::Earliest()));
        CP_REQUIRE_OK(anon);
        CP_REQUIRE(!anon.value().is_named());
        CP_REQUIRE_ERR(anon.value().checkpoint(), ErrorCode::Unsupported);
        for (Sequence i = 0; i < kInitial; ++i) {
            auto v = anon.value().poll();
            CP_REQUIRE_OK(v);
            CP_REQUIRE_EQ(v.value().sequence(), i);
            v.value().advance();
        }

        // Concurrent contention on same name "A" in same process -> MUST return SubscriptionBusy!
        CP_REQUIRE_ERR(q.subscribe(SubscribeOptions::Named("A")), ErrorCode::SubscriptionBusy);

        // Append 300 more messages across multiple segments
        for (Sequence i = kInitial; i < kInitial + kLater; ++i) {
            std::string body = "seg-msg-" + std::to_string(i) + "-" + std::string(400, 'Z');
            CP_REQUIRE_OK(app.value().append(body));
        }
        CP_REQUIRE(count_segment_files(dir.path()) >= 3ULL);
#if CHRONICLEPULSE_ENABLE_METRICS
        CP_REQUIRE(q.metrics().segment_rolls >= 2);
#endif
    }

    // Reopen cold-start and verify "A" resumes from 2, "B" resumes from 1, anonymous starts at 0!
    {
        cfg.open_mode = OpenMode::OpenExisting;
        auto q_res = Queue::open(dir.path(), cfg);
        CP_REQUIRE_OK(q_res);
        auto& q = q_res.value();

        const Sequence total = kInitial + kLater;

        auto subA = q.subscribe(SubscribeOptions::Named("A"));
        CP_REQUIRE_OK(subA);
        CP_REQUIRE_EQ(subA.value().next_sequence(), 2ULL);
        CP_REQUIRE_EQ(subA.value().last_checkpointed_sequence().value(), 2ULL);

        auto subB = q.subscribe(SubscribeOptions::Named("B"));
        CP_REQUIRE_OK(subB);
        CP_REQUIRE_EQ(subB.value().next_sequence(), 1ULL);

        auto anon = q.subscribe(SubscribeOptions::Anonymous());
        CP_REQUIRE_OK(anon);
        CP_REQUIRE_EQ(anon.value().next_sequence(), 0ULL);

        // Drain all three across all segments and verify exact sequence continuity
        for (Sequence i = 2; i < total; ++i) {
            auto v = subA.value().poll();
            CP_REQUIRE_OK(v);
            CP_REQUIRE_EQ(v.value().sequence(), i);
            v.value().advance();
        }
        CP_REQUIRE_ERR(subA.value().poll(), ErrorCode::NoData);
        CP_REQUIRE_OK(subA.value().checkpoint());

        for (Sequence i = 1; i < total; ++i) {
            auto v = subB.value().poll();
            CP_REQUIRE_OK(v);
            CP_REQUIRE_EQ(v.value().sequence(), i);
            v.value().advance();
        }
        CP_REQUIRE_ERR(subB.value().poll(), ErrorCode::NoData);

        for (Sequence i = 0; i < total; ++i) {
            auto v = anon.value().poll();
            CP_REQUIRE_OK(v);
            CP_REQUIRE_EQ(v.value().sequence(), i);
            v.value().advance();
        }
        CP_REQUIRE_ERR(anon.value().poll(), ErrorCode::NoData);
    }
}

CP_TEST(F04_LatestImmediateExit_Policies_StrictMatch_Permissions_And_InvalidNames) {
    TempDir dir("f04_policies");
    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 1024;

    {
        auto q_res = Queue::open(dir.path(), cfg);
        CP_REQUIRE_OK(q_res);
        auto& q = q_res.value();
        auto app = q.create_appender();
        CP_REQUIRE_OK(app);
        for (Sequence i = 0; i < 10; ++i) {
            CP_REQUIRE_OK(app.value().append("pre-" + std::to_string(i)));
        }

        // Invalid names rejected
        CP_REQUIRE_ERR(q.subscribe(SubscribeOptions::Named("")), ErrorCode::InvalidArgument);
        CP_REQUIRE_ERR(q.subscribe(SubscribeOptions::Named(".")), ErrorCode::InvalidArgument);
        CP_REQUIRE_ERR(q.subscribe(SubscribeOptions::Named("..")), ErrorCode::InvalidArgument);
        CP_REQUIRE_ERR(q.subscribe(SubscribeOptions::Named("../evil")), ErrorCode::InvalidArgument);
        CP_REQUIRE_ERR(q.subscribe(SubscribeOptions::Named("a/b")), ErrorCode::InvalidArgument);
        CP_REQUIRE_ERR(q.subscribe(SubscribeOptions::Named(std::string(65, 'a'))), ErrorCode::InvalidArgument);

        // ResumeOnly on missing name -> NotFound!
        CP_REQUIRE_ERR(
            q.subscribe(SubscribeOptions::Named("missing", StartPosition::Earliest(),
                                                NamedOpenPolicy::ResumeOnly)),
            ErrorCode::NotFound);

        // First-time Named("tail_only", Latest) then IMMEDIATE EXIT (no poll, no checkpoint)!
        {
            auto tail_sub = q.subscribe(
                SubscribeOptions::Named("tail_only", StartPosition::Latest()));
            CP_REQUIRE_OK(tail_sub);
            CP_REQUIRE_EQ(tail_sub.value().next_sequence(), 10ULL);
            CP_REQUIRE_EQ(tail_sub.value().last_checkpointed_sequence().value(), 10ULL);
        }

        // Append 5 more messages while tail_only is offline
        for (Sequence i = 10; i < 15; ++i) {
            CP_REQUIRE_OK(app.value().append("post-" + std::to_string(i)));
        }

        // CreateNew on existing name -> AlreadyExists!
        CP_REQUIRE_ERR(
            q.subscribe(SubscribeOptions::Named("tail_only", StartPosition::Earliest(),
                                                NamedOpenPolicy::CreateNew)),
            ErrorCode::AlreadyExists);

        // strict_start_match with conflicting explicit start (0 vs saved 10) -> ConfigMismatch!
        CP_REQUIRE_ERR(
            q.subscribe(SubscribeOptions::Named("tail_only", StartPosition::Earliest(),
                                                NamedOpenPolicy::CreateOrResume, true)),
            ErrorCode::ConfigMismatch);

        // Normal resume (and ResumeOnly) MUST resume at saved 10, NOT 0!
        auto resumed = q.subscribe(
            SubscribeOptions::Named("tail_only", StartPosition::Earliest(),
                                    NamedOpenPolicy::ResumeOnly));
        CP_REQUIRE_OK(resumed);
        CP_REQUIRE_EQ(resumed.value().next_sequence(), 10ULL);
        auto v10 = resumed.value().poll();
        CP_REQUIRE_OK(v10);
        CP_REQUIRE_EQ(v10.value().sequence(), 10ULL);
        CP_REQUIRE_EQ(v10.value().payload_as_string(), "post-10");
        v10.value().advance();
    }

    // Permission check: ReadOnly queue OR unwritable subscriptions/ dir rejects named subscribe!
    {
        QueueConfig ro = cfg;
        ro.open_mode = OpenMode::ReadOnly;
        auto q_ro = Queue::open(dir.path(), ro);
        CP_REQUIRE_OK(q_ro);
        CP_REQUIRE_ERR(q_ro.value().subscribe(SubscribeOptions::Named("tail_only")),
                       ErrorCode::PermissionDenied);
    }

    if (::geteuid() != 0) {
        auto subs_dir = dir.path() / "subscriptions";
        CP_REQUIRE(::chmod(subs_dir.c_str(), 0555) == 0);
        cfg.open_mode = OpenMode::OpenExisting;
        auto q_rw = Queue::open(dir.path(), cfg);
        CP_REQUIRE_OK(q_rw);
        CP_REQUIRE_ERR(q_rw.value().subscribe(SubscribeOptions::Named("new_sub")),
                       ErrorCode::PermissionDenied);
        CP_REQUIRE(::chmod(subs_dir.c_str(), 0755) == 0);
    }
}

CP_TEST_MAIN()
