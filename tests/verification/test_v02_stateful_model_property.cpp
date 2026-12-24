#include "chroniclepulse/chroniclepulse.hpp"
#include "framework/deep_test_framework.hpp"

#include <cstring>
#include <filesystem>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <vector>

using namespace chroniclepulse;
using namespace chroniclepulse::test;
using namespace chroniclepulse::test::deep;

namespace {

// Exact sequential mathematical reference oracle for ChroniclePulse stateful property testing!
struct ReferenceModel {
    std::vector<std::vector<std::byte>> log;
    std::map<std::string, Sequence> durable_checkpoints;
    std::map<std::string, bool> active_named_holders;
};

struct LiveReaderHandle {
    Tailer tailer;
    bool is_named = false;
    std::string name;
    Sequence cursor = 0;
    Sequence saved_ckpt = 0;
    std::optional<ReadView> held_view;
    Sequence held_view_seq = 0;
};

std::vector<std::byte> gen_bytes(std::mt19937_64& rng, size_t len) {
    std::vector<std::byte> v(len);
    uint64_t w = rng();
    for (size_t i = 0; i < len; ++i) {
        if ((i & 7U) == 0U) w = rng();
        v[i] = static_cast<std::byte>((w >> ((i & 7U) * 8U)) & 0xFFU);
    }
    return v;
}

void run_stateful_property_trial(uint64_t seed,
                                 size_t num_steps,
                                 ChecksumMode checksum_mode,
                                 SyncMode sync_mode,
                                 bool preheat_on) {
    CP_SCOPED_TRACE("StatefulTrial seed=" << seed
                    << " crc=" << static_cast<int>(checksum_mode)
                    << " sync=" << static_cast<int>(sync_mode)
                    << " preheat=" << preheat_on);

    TempDir dir("v02_model");
    QueueConfig cfg;
    cfg.segment_size = 65536;     // 64 KiB -> frequent segment rolls!
    cfg.max_message_size = 2048;  // Clear oversize boundary at 2048 B
    cfg.index_spacing = 8;
    cfg.checksum_mode = checksum_mode;
    cfg.sync_mode = sync_mode;
    cfg.preheater.enabled = preheat_on;
    cfg.preheater.trigger_ratio = 0.30;

    ReferenceModel model;
    auto q_res = Queue::open(dir.path(), cfg);
    CP_VERIFY_OK(q_res);
    Queue q = std::move(q_res.value());

    auto app_res = q.create_appender();
    CP_VERIFY_OK(app_res);
    Appender app = std::move(app_res.value());
    std::optional<WriteReservation> active_rsv;
    std::vector<std::byte> pending_rsv_payload;

    std::vector<LiveReaderHandle> readers;
    const std::vector<std::string> kSubNames = {"sub_alpha", "sub_beta", "sub_gamma"};

    std::mt19937_64 rng(seed);

    auto close_all_handles = [&]() {
        if (active_rsv.has_value()) {
            active_rsv->abort();
            active_rsv.reset();
            pending_rsv_payload.clear();
        }
        for (auto& r : readers) {
            r.held_view.reset();
            if (r.is_named) {
                model.active_named_holders[r.name] = false;
            }
        }
        readers.clear();
        app = Appender{};
        q.close();
    };

    for (size_t step = 0; step < num_steps; ++step) {
        CP_SCOPED_TRACE("step=" << step << " model_log_size=" << model.log.size()
                        << " readers=" << readers.size()
                        << " has_rsv=" << active_rsv.has_value());

        // Verify tail_sequence & last_sequence invariant at every single step!
        if (!active_rsv.has_value()) {
            CP_VERIFY_EQ(q.tail_sequence(), model.log.size());
            if (model.log.empty()) {
                CP_VERIFY(!q.last_sequence().has_value());
            } else {
                CP_VERIFY_EQ(q.last_sequence().value(), model.log.size() - 1);
            }
        }

        const uint32_t op = static_cast<uint32_t>(rng() % 100);

        // If a WriteReservation is active, test re-entrancy rejection or commit/abort!
        if (active_rsv.has_value()) {
            const uint32_t sub_op = static_cast<uint32_t>(rng() % 5);
            if (sub_op == 0) {
                // Re-entrant append/reserve MUST fail with ActiveReservation without changing model!
                CP_VERIFY_ERR(app.append("reentrant"), ErrorCode::ActiveReservation);
                CP_VERIFY_ERR(app.reserve(16), ErrorCode::ActiveReservation);
            } else if (sub_op == 1) {
                // Explicit abort
                active_rsv->abort();
                CP_VERIFY(!active_rsv->valid());
                active_rsv.reset();
                pending_rsv_payload.clear();
            } else if (sub_op == 2 && active_rsv->size() != 13) {
                // Wrong commit size -> InvalidLength & auto-abort!
                CP_VERIFY_ERR(active_rsv->commit(13), ErrorCode::InvalidLength);
                CP_VERIFY(!active_rsv->valid());
                active_rsv.reset();
                pending_rsv_payload.clear();
            } else {
                // Valid commit!
                const Sequence expected_seq = model.log.size();
                auto cres = active_rsv->commit();
                CP_VERIFY_OK(cres);
                CP_VERIFY_EQ(cres.value(), expected_seq);
                model.log.push_back(std::move(pending_rsv_payload));
                active_rsv.reset();
                pending_rsv_payload.clear();
            }
            continue;
        }

        if (op < 24) {
            // 1. Single append (empty, normal, max_message_size, or oversized!)
            size_t len = 0;
            const uint32_t kind = static_cast<uint32_t>(rng() % 12);
            if (kind == 0) len = 0;
            else if (kind == 1) len = cfg.max_message_size;
            else if (kind == 2) len = cfg.max_message_size + 1 + (rng() % 100);  // Oversized!
            else len = 1 + static_cast<size_t>(rng() % 700);

            auto payload = gen_bytes(rng, len);
            auto res = app.append(ByteSpan(payload));
            if (len > cfg.max_message_size) {
                CP_VERIFY_ERR(res, ErrorCode::MessageTooLarge);
            } else {
                CP_VERIFY_OK(res);
                CP_VERIFY_EQ(res.value(), model.log.size());
                model.log.push_back(std::move(payload));
            }
        } else if (op < 34) {
            // 2. Begin WriteReservation (valid or oversized)
            const bool oversize = ((rng() % 8) == 0);
            const size_t len = oversize ? (cfg.max_message_size + 8)
                                        : ((rng() % 10 == 0) ? 0 : static_cast<size_t>(1 + rng() % 1200));
            auto rsv = app.reserve(len);
            if (oversize) {
                CP_VERIFY_ERR(rsv, ErrorCode::MessageTooLarge);
            } else {
                CP_VERIFY_OK(rsv);
                CP_VERIFY_EQ(rsv.value().sequence(), model.log.size());
                pending_rsv_payload = gen_bytes(rng, len);
                if (len > 0) {
                    std::memcpy(rsv.value().buffer().data(), pending_rsv_payload.data(), len);
                }
                active_rsv.emplace(std::move(rsv.value()));
            }
        } else if (op < 44) {
#if CHRONICLEPULSE_ENABLE_BATCH
            // 3. Batch append (0..12 items, occasionally injecting an oversized item mid-batch or max_bytes cap!)
            const size_t count = static_cast<size_t>(rng() % 10);
            std::vector<std::vector<std::byte>> items(count);
            std::vector<ByteSpan> spans(count);
            const bool inject_oversize = (count > 0 && (rng() % 6) == 0);
            const size_t bad_idx = inject_oversize ? static_cast<size_t>(rng() % count) : count;

            for (size_t i = 0; i < count; ++i) {
                const size_t len = (i == bad_idx) ? (cfg.max_message_size + 17)
                                                  : static_cast<size_t>(rng() % 450);
                items[i] = gen_bytes(rng, len);
                spans[i] = ByteSpan(items[i]);
            }

            BatchOptions bopt;
            bopt.max_messages = ((rng() % 5) == 0) ? std::max<size_t>(1, count / 2) : 1024;
            bopt.max_bytes = ((rng() % 5) == 0) ? 600 : (4ULL * 1024ULL * 1024ULL);

            // Compute exact expected model behavior!
            const size_t limit = std::min(count, bopt.max_messages);
            size_t exp_committed = 0;
            size_t exp_bytes = 0;
            ErrorCode exp_code = ErrorCode::Ok;
            size_t exp_failed_idx = 0;
            for (size_t i = 0; i < limit; ++i) {
                if (i > 0 && exp_bytes + items[i].size() > bopt.max_bytes) {
                    break;
                }
                if (items[i].size() > cfg.max_message_size) {
                    exp_code = ErrorCode::MessageTooLarge;
                    exp_failed_idx = i;
                    break;
                }
                exp_bytes += items[i].size();
                ++exp_committed;
            }

            const Sequence exp_first = (exp_committed > 0) ? model.log.size() : kInvalidSequence;
            auto br = app.append_batch(spans, bopt);
            CP_VERIFY_EQ(br.status.code, exp_code);
            CP_VERIFY_EQ(br.committed_count, exp_committed);
            if (exp_committed > 0) {
                CP_VERIFY_EQ(br.first_sequence, exp_first);
            }
            if (exp_code != ErrorCode::Ok) {
                CP_VERIFY_EQ(br.failed_index, exp_failed_idx);
            }
            for (size_t i = 0; i < exp_committed; ++i) {
                model.log.push_back(std::move(items[i]));
            }
#endif
        } else if (op < 56) {
            // 4. Open a new anonymous or named reader (or test policy / busy errors)
            if (readers.size() < 8 && (rng() % 2 == 0)) {
                // Anonymous reader
                StartPosition sp = StartPosition::Earliest();
                Sequence exp_start = 0;
                const uint32_t sk = static_cast<uint32_t>(rng() % 4);
                if (sk == 1) {
                    sp = StartPosition::Latest();
                    exp_start = model.log.size();
                } else if (sk == 2) {
                    exp_start = model.log.empty() ? 0 : (rng() % (model.log.size() + 1));
                    sp = StartPosition::AtSequence(exp_start);
                } else if (sk == 3) {
                    // Out-of-range AtSequence!
                    auto bad = q.subscribe(
                        SubscribeOptions::Anonymous(StartPosition::AtSequence(model.log.size() + 1 + (rng() % 5))));
                    CP_VERIFY_ERR(bad, ErrorCode::OutOfRange);
                    continue;
                }
                auto tr = q.subscribe(SubscribeOptions::Anonymous(sp));
                CP_VERIFY_OK(tr);
                CP_VERIFY_EQ(tr.value().next_sequence(), exp_start);
                readers.push_back(LiveReaderHandle{
                    std::move(tr.value()), false, {}, exp_start, 0, std::nullopt, 0});
            } else if (readers.size() < 8) {
                // Named reader
                const std::string& nm = kSubNames[rng() % kSubNames.size()];
                const bool busy = model.active_named_holders[nm];
                const bool has_ckpt = (model.durable_checkpoints.find(nm) != model.durable_checkpoints.end());

                NamedOpenPolicy pol = NamedOpenPolicy::CreateOrResume;
                const uint32_t pk = static_cast<uint32_t>(rng() % 4);
                if (pk == 1) pol = NamedOpenPolicy::ResumeOnly;
                else if (pk == 2) pol = NamedOpenPolicy::CreateNew;

                const bool use_latest = ((rng() % 2) == 0);
                StartPosition sp = use_latest ? StartPosition::Latest() : StartPosition::Earliest();

                auto tr = q.subscribe(SubscribeOptions::Named(nm, sp, pol));
                if (busy) {
                    CP_VERIFY_ERR(tr, ErrorCode::SubscriptionBusy);
                } else if (!has_ckpt && pol == NamedOpenPolicy::ResumeOnly) {
                    CP_VERIFY_ERR(tr, ErrorCode::NotFound);
                } else if (has_ckpt && pol == NamedOpenPolicy::CreateNew) {
                    CP_VERIFY_ERR(tr, ErrorCode::AlreadyExists);
                } else {
                    CP_VERIFY_OK(tr);
                    Sequence exp_seq = has_ckpt ? model.durable_checkpoints[nm]
                                                : (use_latest ? model.log.size() : 0ULL);
                    model.durable_checkpoints[nm] = exp_seq;
                    model.active_named_holders[nm] = true;
                    CP_VERIFY_EQ(tr.value().next_sequence(), exp_seq);
                    CP_VERIFY_EQ(tr.value().last_checkpointed_sequence().value(), exp_seq);
                    readers.push_back(LiveReaderHandle{
                        std::move(tr.value()), true, nm, exp_seq, exp_seq, std::nullopt, 0});
                }
            }
        } else if (op < 80 && !readers.empty()) {
            // 5. Reader poll / advance / drop-without-advance / poll_copy / poll_wait!
            auto& r = readers[rng() % readers.size()];
            if (r.held_view.has_value()) {
                // Verify ActiveView protection while view is held!
                if ((rng() % 3) == 0) {
                    CP_VERIFY_ERR(r.tailer.poll(), ErrorCode::ActiveView);
                    if (r.is_named) {
                        CP_VERIFY_ERR(r.tailer.checkpoint(), ErrorCode::ActiveView);
                    } else {
                        CP_VERIFY_ERR(r.tailer.seek(0), ErrorCode::ActiveView);
                    }
                }
                // Verify held ReadView payload STILL matches model (even if writer rolled segments since!)
                const auto& exp = model.log[r.held_view_seq];
                CP_VERIFY_EQ(r.held_view->sequence(), r.held_view_seq);
                CP_VERIFY_EQ(r.held_view->size(), exp.size());
                if (!exp.empty()) {
                    CP_VERIFY_EQ(std::memcmp(r.held_view->payload().data(), exp.data(), exp.size()), 0);
                }

                if ((rng() % 4) == 0) {
                    // Drop ReadView WITHOUT advance() -> cursor MUST stay at held_view_seq!
                    r.held_view.reset();
                    CP_VERIFY_EQ(r.tailer.next_sequence(), r.cursor);
                } else {
                    // Advance and release
                    r.held_view->advance();
                    r.held_view.reset();
                    r.cursor += 1;
                    CP_VERIFY_EQ(r.tailer.next_sequence(), r.cursor);
                }
            } else {
                const uint32_t pm = static_cast<uint32_t>(rng() % 3);
                if (pm == 0) {
                    // Borrowed poll (sometimes keep ReadView alive across subsequent steps!)
                    auto v = r.tailer.poll();
                    if (r.cursor == model.log.size()) {
                        CP_VERIFY_ERR(v, ErrorCode::NoData);
                    } else {
                        CP_VERIFY_OK(v);
                        const auto& exp = model.log[r.cursor];
                        CP_VERIFY_EQ(v.value().sequence(), r.cursor);
                        CP_VERIFY_EQ(v.value().size(), exp.size());
                        if (!exp.empty()) {
                            CP_VERIFY_EQ(std::memcmp(v.value().payload().data(), exp.data(), exp.size()), 0);
                        }
                        if ((rng() % 3) == 0) {
                            // Hold view across future steps (segment rolls, appends, other polls)!
                            r.held_view_seq = r.cursor;
                            r.held_view.emplace(std::move(v.value()));
                        } else {
                            v.value().advance();
                            r.cursor += 1;
                        }
                    }
                } else if (pm == 1) {
                    // Copy poll
                    std::vector<std::byte> out;
                    auto s = r.tailer.poll_copy(out);
                    if (r.cursor == model.log.size()) {
                        CP_VERIFY_ERR(s, ErrorCode::NoData);
                    } else {
                        CP_VERIFY_OK(s);
                        CP_VERIFY_EQ(s.value(), r.cursor);
                        CP_VERIFY(out == model.log[r.cursor]);
                        r.cursor += 1;
                    }
                } else {
                    // Short poll_wait
                    auto v = r.tailer.poll_wait(std::chrono::microseconds(20));
                    if (r.cursor == model.log.size()) {
                        CP_VERIFY_ERR(v, ErrorCode::NoData);
                    } else {
                        CP_VERIFY_OK(v);
                        CP_VERIFY_EQ(v.value().sequence(), r.cursor);
                        CP_VERIFY_EQ(v.value().size(), model.log[r.cursor].size());
                        v.value().advance();
                        r.cursor += 1;
                    }
                }
            }
        } else if (op < 90 && !readers.empty()) {
            // 6. Seek / Checkpoint / Close single reader
            const size_t idx = static_cast<size_t>(rng() % readers.size());
            auto& r = readers[idx];
            if (r.held_view.has_value()) {
                r.held_view->advance();
                r.held_view.reset();
                r.cursor += 1;
            }
            const uint32_t act = static_cast<uint32_t>(rng() % 3);
            if (act == 0) {
                // Checkpoint
                auto st = r.tailer.checkpoint();
                if (!r.is_named) {
                    CP_VERIFY_EQ(st.code, ErrorCode::Unsupported);
                } else {
                    CP_VERIFY(st.ok());
                    r.saved_ckpt = r.cursor;
                    model.durable_checkpoints[r.name] = r.cursor;
                    CP_VERIFY_EQ(r.tailer.last_checkpointed_sequence().value(), r.cursor);
                }
            } else if (act == 1) {
                // Seek
                const bool oob = ((rng() % 5) == 0);
                const Sequence target = oob ? (model.log.size() + 1 + (rng() % 10))
                                            : (model.log.empty() ? 0 : (rng() % (model.log.size() + 1)));
                auto st = r.tailer.seek(target);
                if (r.is_named) {
                    CP_VERIFY_EQ(st.code, ErrorCode::Unsupported);
                    CP_VERIFY_EQ(r.tailer.next_sequence(), r.cursor);
                } else if (oob) {
                    CP_VERIFY_EQ(st.code, ErrorCode::OutOfRange);
                    CP_VERIFY_EQ(r.tailer.next_sequence(), r.cursor);
                } else {
                    CP_VERIFY(st.ok());
                    r.cursor = target;
                    CP_VERIFY_EQ(r.tailer.next_sequence(), target);
                }
            } else {
                // Close reader (note: uncheckpointed progress MUST NOT be saved!)
                if (r.is_named) {
                    model.active_named_holders[r.name] = false;
                }
                readers.erase(readers.begin() + static_cast<std::ptrdiff_t>(idx));
            }
        } else if (op < 96) {
            // 7. Delete/corrupt auxiliary sparse index or rebuild_all_indexes or flush!
            const uint32_t maint = static_cast<uint32_t>(rng() % 3);
            if (maint == 0) {
                std::error_code ec;
                for (const auto& entry : std::filesystem::directory_iterator(dir.path() / "indexes", ec)) {
                    std::filesystem::remove(entry.path(), ec);
                }
            } else if (maint == 1) {
                CP_VERIFY(q.rebuild_all_indexes().ok());
            } else {
                CP_VERIFY(q.flush().ok());
            }
        } else {
            // 8. Full Cold Close -> ReadOnly Audit -> RW Reopen!
            close_all_handles();

            {
                QueueConfig ro = cfg;
                ro.open_mode = OpenMode::ReadOnly;
                auto q_ro = Queue::open(dir.path(), ro);
                CP_VERIFY_OK(q_ro);
                CP_VERIFY_EQ(q_ro.value().tail_sequence(), model.log.size());
                auto tro = q_ro.value().subscribe();
                CP_VERIFY_OK(tro);
                if (!model.log.empty()) {
                    Sequence probe = rng() % model.log.size();
                    CP_VERIFY(tro.value().seek(probe).ok());
                    auto v = tro.value().poll();
                    CP_VERIFY_OK(v);
                    CP_VERIFY_EQ(v.value().sequence(), probe);
                    CP_VERIFY_EQ(v.value().size(), model.log[probe].size());
                    v.value().advance();
                }
            }

            QueueConfig rw = cfg;
            rw.open_mode = OpenMode::OpenExisting;
            auto q_rw = Queue::open(dir.path(), rw);
            CP_VERIFY_OK(q_rw);
            q = std::move(q_rw.value());
            auto new_app = q.create_appender();
            CP_VERIFY_OK(new_app);
            app = std::move(new_app.value());
        }
    }

    // Final full drain & independent raw-disk software oracle audit!
    close_all_handles();

    {
        QueueConfig ro = cfg;
        ro.open_mode = OpenMode::ReadOnly;
        auto q_ro = Queue::open(dir.path(), ro);
        CP_VERIFY_OK(q_ro);
        auto t = q_ro.value().subscribe();
        CP_VERIFY_OK(t);
        for (size_t i = 0; i < model.log.size(); ++i) {
            auto v = t.value().poll();
            CP_VERIFY_OK(v);
            CP_VERIFY_EQ(v.value().sequence(), i);
            CP_VERIFY_EQ(v.value().size(), model.log[i].size());
            if (!model.log[i].empty()) {
                CP_VERIFY_EQ(std::memcmp(v.value().payload().data(), model.log[i].data(),
                                         model.log[i].size()),
                             0);
            }
            v.value().advance();
        }
        CP_VERIFY_ERR(t.value().poll(), ErrorCode::NoData);
    }

    auto audit = audit_queue_directory_on_disk(dir.path(), true, false);
    if (!audit.ok) {
        throw TestFailure("Final disk oracle audit failed: " + audit.error_detail);
    }
    CP_VERIFY_EQ(audit.total_records, model.log.size());
}

}  // namespace

CP_TEST(V02_StatefulReferenceModelPropertyCheck_MultiSeedAndModes) {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    constexpr size_t kSteps = 800;
    constexpr size_t kSeeds = 4;
#else
    constexpr size_t kSteps = 2200;
    constexpr size_t kSeeds = 6;
#endif
    const uint64_t base = global_seed();
    for (size_t s = 0; s < kSeeds; ++s) {
        const ChecksumMode cm = (s % 4 == 3) ? ChecksumMode::None : ChecksumMode::Crc32c;
        const SyncMode sm = (s == 1) ? SyncMode::FsyncSegment : SyncMode::None;
        const bool preheat = ((s % 2) == 0);
        run_stateful_property_trial(base + s * 7919ULL, kSteps, cm, sm, preheat);
    }
    // Also exercise FsyncEveryRecord mode explicitly!
    run_stateful_property_trial(base + 99991ULL, 180, ChecksumMode::Crc32c,
                                SyncMode::FsyncEveryRecord, false);
}

CP_DEEP_TEST_MAIN()
