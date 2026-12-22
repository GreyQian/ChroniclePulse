#include "core/queue_impl.hpp"
#include "checkpoint/checkpoint_store.hpp"
#include "chroniclepulse/platform.hpp"
#include "recovery/fault_injection.hpp"
#include "storage/filesystem.hpp"
#include "storage/metadata.hpp"

#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <unistd.h>

namespace chroniclepulse::detail {

namespace {

bool is_valid_candidate_or_higher_segment(const std::string& filename,
                                          SegmentId tail_seg_id) {
    if (filename.rfind("cand_", 0) == 0 && filename.size() > 4 &&
        filename.compare(filename.size() - 4, 4, ".tmp") == 0) {
        return true;
    }
    if (filename.rfind("seg_", 0) == 0 && filename.size() == 18 &&
        filename.compare(14, 4, ".cpq") == 0) {
        try {
            SegmentId id = std::stoull(filename.substr(4, 10));
            return id > tail_seg_id;
        } catch (...) {
            return false;
        }
    }
    return false;
}

}  // namespace

QueueImpl::~QueueImpl() {
    close();
}

AppenderState::AppenderState(QueueImpl* owner) noexcept
    : metrics_owner(owner),
      metrics_stripe(owner ? owner->metrics().acquire_writer_stripe() : 0),
      fc_slot(owner ? owner->acquire_fc_slot() : kNoFcSlot) {}

AppenderState::~AppenderState() {
    if (metrics_owner != nullptr) {
        metrics_owner->release_fc_slot(fc_slot);
        metrics_owner->metrics().release_writer_stripe(metrics_stripe);
    }
}

size_t QueueImpl::acquire_fc_slot() noexcept {
    active_appenders_.fetch_add(1, std::memory_order_relaxed);
    for (size_t i = 0; i < kMaxFcSlots; ++i) {
        bool expected = false;
        if (fc_slots_[i].claimed.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            fc_slots_[i].state.store(static_cast<uint32_t>(FcSlotState::Idle),
                                     std::memory_order_relaxed);
            uint32_t prev_bound = fc_slot_bound_.load(std::memory_order_relaxed);
            const uint32_t need_bound = static_cast<uint32_t>(i + 1);
            while (need_bound > prev_bound &&
                   !fc_slot_bound_.compare_exchange_weak(
                       prev_bound, need_bound, std::memory_order_release,
                       std::memory_order_relaxed)) {
            }
            return i;
        }
    }
    return AppenderState::kNoFcSlot;
}

void QueueImpl::release_fc_slot(size_t slot_idx) noexcept {
    if (slot_idx < kMaxFcSlots) {
        fc_slots_[slot_idx].state.store(static_cast<uint32_t>(FcSlotState::Idle),
                                        std::memory_order_relaxed);
        fc_slots_[slot_idx].claimed.store(false, std::memory_order_release);
    }
    active_appenders_.fetch_sub(1, std::memory_order_relaxed);
}

TailerState::TailerState(QueueImpl* owner) noexcept
    : BiasedRefBase<TailerState>(0),
      metrics_owner(owner),
      metrics_stripe(owner ? owner->metrics().acquire_reader_stripe() : 0) {}

TailerState::~TailerState() {
    if (cached_pin != nullptr) {
        cached_pin->release_owner();
        cached_pin = nullptr;
    }
    if (metrics_owner != nullptr) {
        metrics_owner->metrics().release_reader_stripe(metrics_stripe);
    }
}

void QueueImpl::ensure_preheater_started() noexcept {
    if (!preheater_) {
        return;
    }
    std::lock_guard<std::mutex> lk(preheater_mu_);
    if (!closed_.load(std::memory_order_acquire)) {
        preheater_->start();
    }
}

void QueueImpl::close() noexcept {
    {
        std::lock_guard<std::mutex> lk(preheater_mu_);
        bool expected = false;
        if (!closed_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            return;
        }
        if (preheater_) {
            preheater_->stop();
        }
    }
    {
        std::unique_lock<std::shared_mutex> lk(seg_cache_mu_);
        seg_cache_.clear();
        idx_cache_.clear();
        sealed_next_base_cache_.clear();
    }
    alive_lock_.unlock();
}

Result<std::shared_ptr<QueueImpl>> QueueImpl::open(const std::filesystem::path& dir,
                                                   const QueueConfig& config) {
    if (dir.empty()) {
        return Status::Error(ErrorCode::InvalidArgument, "queue directory path is empty");
    }

    // 1. Verify filesystem is a supported local POSIX filesystem (F01).
    auto fs_res = probe_filesystem(dir, config.allow_tmpfs);
    if (!fs_res) {
        return fs_res.status();
    }
    if (!fs_res.value().supported) {
        return Status::Error(ErrorCode::UnsupportedPlatform,
                             "unsupported filesystem (" + fs_res.value().fs_name +
                                 "): " + fs_res.value().reason);
    }

    auto impl = std::shared_ptr<QueueImpl>(new QueueImpl());
    impl->dir_ = dir;
    impl->locks_dir_ = dir / "locks";
    impl->runtime_dir_ = dir / "runtime";
    impl->segments_dir_ = dir / "segments";
    impl->indexes_dir_ = dir / "indexes";
    impl->subscriptions_dir_ = dir / "subscriptions";
    impl->config_ = config;

    const auto meta_path = dir / "queue.meta";

    // 2. ReadOnly open path: NEVER creates or modifies any file in dir!
    if (config.open_mode == OpenMode::ReadOnly) {
        std::error_code ec;
        if (!std::filesystem::exists(meta_path, ec)) {
            return Status::Error(ErrorCode::NotFound,
                                 "queue.meta not found in " + dir.string());
        }
        auto loaded = load_queue_meta(meta_path, config);
        if (!loaded) {
            return loaded.status();
        }
        impl->queue_id_ = loaded.value().queue_id;
        impl->config_ = loaded.value().effective_config;
        impl->config_.open_mode = OpenMode::ReadOnly;

        // Verify at least segment 0 exists and is valid.
        auto seg0 = impl->get_or_open_segment(0, false);
        if (!seg0) {
            return seg0.status();
        }
        return impl;
    }

    // 3. Read-Write open path: prepare directories before locking if allowed.
    std::error_code ec;
    const bool meta_exists_before = std::filesystem::exists(meta_path, ec);
    if (config.open_mode == OpenMode::OpenExisting && !meta_exists_before) {
        return Status::Error(ErrorCode::NotFound, "queue does not exist: " + dir.string());
    }
    if (config.open_mode == OpenMode::CreateNew && meta_exists_before) {
        return Status::Error(ErrorCode::AlreadyExists,
                             "queue already exists: " + dir.string());
    }

    for (const auto& d : {impl->dir_, impl->locks_dir_, impl->runtime_dir_,
                          impl->segments_dir_, impl->indexes_dir_, impl->subscriptions_dir_}) {
        auto st = create_directory_if_missing(d);
        if (!st.ok()) {
            return st;
        }
    }

    // 4. Acquire exclusive init.lock to serialize concurrent opens and cold-start recovery.
    auto init_lock_res = FlockGuard::lock_exclusive(impl->locks_dir_ / "init.lock", false);
    if (!init_lock_res) {
        return init_lock_res.status();
    }
    FlockGuard init_lock = std::move(init_lock_res.value());

    // Re-check queue.meta inside init.lock to eliminate TOCTOU across processes!
    const bool meta_exists = std::filesystem::exists(meta_path, ec);
    if (config.open_mode == OpenMode::CreateNew && meta_exists) {
        return Status::Error(ErrorCode::AlreadyExists,
                             "queue already exists: " + dir.string());
    }
    if (config.open_mode == OpenMode::OpenExisting && !meta_exists) {
        return Status::Error(ErrorCode::NotFound, "queue does not exist: " + dir.string());
    }

    bool newly_created = false;
    Result<LoadedQueueMeta> meta_res =
        meta_exists ? load_queue_meta(meta_path, config)
                    : create_queue_meta(impl->dir_, config);
    if (!meta_res) {
        return meta_res.status();
    }
    newly_created = !meta_exists;
    impl->queue_id_ = meta_res.value().queue_id;
    impl->config_ = meta_res.value().effective_config;

    // 5. Probe alive.lock: LOCK_EX|LOCK_NB succeeds iff ZERO active participants exist.
    const auto alive_lock_path = impl->locks_dir_ / "alive.lock";
    const auto ctrl_path = impl->runtime_dir_ / "control.shm";

    auto alive_ex = FlockGuard::lock_exclusive(alive_lock_path, true);
    if (alive_ex.ok()) {
        // Cold start: we are the sole participant. Recover authoritative tail and rebuild control.shm.
        impl->alive_lock_ = std::move(alive_ex.value());

        auto tail_res = impl->cold_start_recover_segments(newly_created);
        if (!tail_res) {
            return tail_res.status();
        }
        const TailLocation& tail = tail_res.value();

        auto ctrl_res = ControlBlockHandle::create_fresh(
            ctrl_path, impl->queue_id_, tail.segment_id, tail.offset,
            tail.next_sequence, tail.prev_record_offset);
        if (!ctrl_res) {
            return ctrl_res.status();
        }
        impl->control_ = std::move(ctrl_res.value());

        // Atomically downgrade alive.lock from LOCK_EX to LOCK_SH while still holding init.lock.
        auto dg = impl->alive_lock_.downgrade_to_shared();
        if (!dg.ok()) {
            return dg;
        }
    } else if (alive_ex.error_code() == ErrorCode::SubscriptionBusy) {
        // Active participants exist: take LOCK_SH and attach to existing control.shm.
        auto alive_sh = FlockGuard::lock_shared(alive_lock_path, false);
        if (!alive_sh) {
            return alive_sh.status();
        }
        impl->alive_lock_ = std::move(alive_sh.value());

        auto ctrl_res = ControlBlockHandle::attach_existing(ctrl_path, impl->queue_id_, true);
        if (!ctrl_res) {
            return ctrl_res.status();
        }
        impl->control_ = std::move(ctrl_res.value());
    } else {
        return alive_ex.status();
    }

    init_lock.unlock();

    if (impl->config_.preheater.enabled && !impl->is_read_only()) {
        const double ratio =
            (impl->config_.preheater.trigger_ratio > 0.0 &&
             impl->config_.preheater.trigger_ratio <= 1.0)
                ? impl->config_.preheater.trigger_ratio
                : 0.70;
        impl->preheat_trigger_offset_ =
            static_cast<uint64_t>(static_cast<double>(impl->config_.segment_size) * ratio);
        impl->preheater_ = std::make_unique<SegmentPreheater>(
            impl->segments_dir_, impl->indexes_dir_, impl->config_.segment_size,
            impl->config_.index_spacing, impl->config_.enable_sparse_index,
            impl->config_.preheater, &impl->control_);
        // Started lazily on first create_appender() so consumer-only processes incur zero overhead.
    }

    return impl;
}

Result<std::shared_ptr<Segment>> QueueImpl::get_or_open_segment(SegmentId id, bool writable) {
    if (writable && is_read_only()) {
        return Status::Error(ErrorCode::PermissionDenied,
                             "cannot open writable segment on read-only queue");
    }
    {
        std::shared_lock<std::shared_mutex> lk(seg_cache_mu_);
        auto it = seg_cache_.find(id);
        if (it != seg_cache_.end()) {
            if (!writable || it->second->writable()) {
                return it->second;
            }
        }
    }

    std::unique_lock<std::shared_mutex> lk(seg_cache_mu_);
    auto it = seg_cache_.find(id);
    if (it != seg_cache_.end()) {
        if (!writable || it->second->writable()) {
            return it->second;
        }
    }

    auto seg_path = segments_dir_ / segment_filename(id);
    auto seg_res = Segment::open_existing(
        seg_path, queue_id_, id, config_.segment_size, writable);
    if (!seg_res) {
        return seg_res.status();
    }
    seg_cache_[id] = seg_res.value();
    return seg_res.value();
}

void QueueImpl::cache_segment(const std::shared_ptr<Segment>& seg) {
    if (!seg) {
        return;
    }
    std::unique_lock<std::shared_mutex> lk(seg_cache_mu_);
    seg_cache_[seg->segment_id()] = seg;
}

std::shared_ptr<SparseIndex> QueueImpl::get_or_open_index(const Segment& seg, bool writable) {
    if (!config_.enable_sparse_index) {
        return nullptr;
    }
    if (writable && is_read_only()) {
        return nullptr;
    }
    const SegmentId id = seg.segment_id();
    {
        std::shared_lock<std::shared_mutex> lk(seg_cache_mu_);
        auto it = idx_cache_.find(id);
        if (it != idx_cache_.end()) {
            if (!writable || it->second->writable()) {
                return it->second;
            }
        }
    }

    auto idx_path = indexes_dir_ / index_filename(id);
    auto open_res = SparseIndex::open_existing(
        idx_path, queue_id_, id, seg.base_sequence(),
        config_.segment_size, config_.index_spacing, writable);
    if (!open_res) {
        return nullptr;
    }

    std::unique_lock<std::shared_mutex> lk(seg_cache_mu_);
    idx_cache_[id] = open_res.value();
    return open_res.value();
}

void QueueImpl::maybe_record_index_anchor(const Segment& seg,
                                          Sequence seq,
                                          uint64_t record_offset) noexcept {
    if (!config_.enable_sparse_index || seq < seg.base_sequence()) {
        return;
    }
    const uint64_t rel = seq - seg.base_sequence();
    if ((rel % config_.index_spacing) != 0) [[likely]] {
        return;
    }
    auto idx = get_or_open_index(seg, true);
    if (idx) {
        idx->maybe_record_anchor(seq, record_offset);
    }
}

void QueueImpl::maybe_record_index_anchor_cached(const Segment& seg,
                                                 Sequence seq,
                                                 uint64_t record_offset,
                                                 std::shared_ptr<SparseIndex>& cached_idx,
                                                 SegmentId& cached_idx_seg_id) noexcept {
    if (!config_.enable_sparse_index || seq < seg.base_sequence()) {
        return;
    }
    const uint64_t rel = seq - seg.base_sequence();
    if ((rel % config_.index_spacing) != 0) [[likely]] {
        return;
    }
    const SegmentId sid = seg.segment_id();
    if (!cached_idx || cached_idx_seg_id != sid || !cached_idx->writable()) {
        cached_idx = get_or_open_index(seg, true);
        cached_idx_seg_id = sid;
    }
    if (cached_idx) [[likely]] {
        cached_idx->maybe_record_anchor(seq, record_offset);
    }
}

void QueueImpl::cleanup_orphan_files_after_tail(SegmentId tail_seg_id) noexcept {
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(segments_dir_, ec)) {
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        const std::string fname = entry.path().filename().string();
        if (is_valid_candidate_or_higher_segment(fname, tail_seg_id)) {
            ::unlink(entry.path().c_str());
        }
    }
    for (const auto& entry : std::filesystem::directory_iterator(indexes_dir_, ec)) {
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        const std::string fname = entry.path().filename().string();
        if (fname.size() > 4 && fname.compare(fname.size() - 4, 4, ".tmp") == 0) {
            ::unlink(entry.path().c_str());
        }
    }
}

Result<TailLocation> QueueImpl::cold_start_recover_segments(bool create_seg0_if_missing) {
    auto seg0_path = segments_dir_ / segment_filename(0);
    std::error_code ec;
    std::shared_ptr<Segment> seg;

    if (!std::filesystem::exists(seg0_path, ec)) {
        if (!create_seg0_if_missing) {
            return Status::Error(ErrorCode::MissingSegment,
                                 "existing queue is missing segment 0");
        }
        const bool prefault0 = config_.preheater.enabled && config_.preheater.prefault_pages;
        auto created = Segment::create_new(
            segments_dir_, queue_id_, 0, 0, config_.segment_size,
            config_.sync_mode, prefault0, nullptr);
        if (!created) {
            return created.status();
        }
        seg = created.value();
        cache_segment(seg);
        if (config_.enable_sparse_index) {
            auto idx_res = SparseIndex::create_new(
                indexes_dir_, queue_id_, 0, 0, config_.segment_size, config_.index_spacing);
            if (idx_res.ok()) {
                std::unique_lock<std::shared_mutex> lk(seg_cache_mu_);
                idx_cache_[0] = idx_res.value();
            }
        }
        return TailLocation{0, kSegmentHeaderSize, 0, 0, seg};
    }

    auto seg_res = get_or_open_segment(0, true);
    if (!seg_res) {
        return seg_res.status();
    }
    seg = seg_res.value();
    if (seg->base_sequence() != 0) {
        return Status::Error(ErrorCode::CorruptedData,
                             "segment 0 base_sequence must be 0");
    }

    SegmentId seg_id = 0;
    uint64_t offset = kSegmentHeaderSize;
    Sequence expected_seq = 0;
    uint64_t prev_offset = 0;
    const bool verify_crc = (config_.checksum_mode == ChecksumMode::Crc32c);

    while (true) {
        auto slot = seg->inspect_slot(offset, expected_seq, config_.max_message_size, verify_crc);
        if (slot.kind == ReadRecordResult::Kind::Committed) {
            prev_offset = offset;
            offset = slot.next_offset;
            expected_seq = slot.sequence + 1;
            continue;
        }
        if (slot.kind == ReadRecordResult::Kind::Sealed) {
            SegmentId next_id = slot.sealed.next_segment_id;
            Sequence next_base = slot.sealed.next_base_sequence;
            auto next_seg_res = get_or_open_segment(next_id, true);
            if (!next_seg_res) {
                return next_seg_res.status();
            }
            if (next_seg_res.value()->base_sequence() != next_base) {
                return Status::Error(ErrorCode::CorruptedData,
                                     "chained segment base_sequence mismatch");
            }
            seg = next_seg_res.value();
            seg_id = next_id;
            offset = kSegmentHeaderSize;
            prev_offset = 0;
            continue;
        }
        if (slot.kind == ReadRecordResult::Kind::NoData) {
            // If interrupted mid-write (Writing), cleanly reset tail slot to Empty.
            uint64_t raw = seg->load_state_acquire(offset);
            if (decode_state(raw) == RecordState::Writing) {
                seg->abort_write(offset);
            }
            break;
        }
        // CorruptedData: never truncate or silently skip!
        return slot.to_error_status();
    }

    cleanup_orphan_files_after_tail(seg_id);
    return TailLocation{seg_id, offset, expected_seq, prev_offset, seg};
}

Status QueueImpl::recover_tail_after_owner_dead_locked() {
    if (control_.is_corrupted()) {
        return Status::Error(ErrorCode::CorruptedData,
                             "queue already marked corrupted; refusing write recovery");
    }

    const ControlBlock* cb = control_.block();
    SegmentId hint_seg_id =
        std::atomic_ref<uint64_t>(const_cast<uint64_t&>(cb->active_segment_id))
            .load(std::memory_order_acquire);
    uint64_t hint_offset =
        std::atomic_ref<uint64_t>(const_cast<uint64_t&>(cb->tail_offset))
            .load(std::memory_order_acquire);
    Sequence hint_seq =
        std::atomic_ref<uint64_t>(const_cast<uint64_t&>(cb->published_seq_end))
            .load(std::memory_order_acquire);
    uint64_t hint_prev =
        std::atomic_ref<uint64_t>(const_cast<uint64_t&>(cb->prev_record_offset))
            .load(std::memory_order_acquire);

    const bool verify_crc = (config_.checksum_mode == ChecksumMode::Crc32c);
    std::shared_ptr<Segment> seg;
    SegmentId seg_id = 0;
    uint64_t offset = kSegmentHeaderSize;
    Sequence expected_seq = 0;
    uint64_t prev_offset = 0;

    // Attempt O(1) verification of control block hint boundary first.
    bool hint_verified = false;
    auto hint_seg_res = get_or_open_segment(hint_seg_id, true);
    if (hint_seg_res.ok()) {
        auto candidate = hint_seg_res.value();
        if (hint_offset == kSegmentHeaderSize && hint_prev == 0 &&
            candidate->base_sequence() == hint_seq) {
            hint_verified = true;
        } else if (hint_prev >= kSegmentHeaderSize && hint_prev < hint_offset &&
                   hint_seq > candidate->base_sequence()) {
            auto prev_check = candidate->verify_committed_at(
                hint_prev, hint_seq - 1, config_.max_message_size, verify_crc);
            if (prev_check.kind == ReadRecordResult::Kind::Committed &&
                prev_check.next_offset == hint_offset) {
                hint_verified = true;
            }
        }
        if (hint_verified) {
            seg = candidate;
            seg_id = hint_seg_id;
            offset = hint_offset;
            expected_seq = hint_seq;
            prev_offset = hint_prev;
        }
    }

    // Fallback: scan from segment 0 along the authoritative published chain.
    if (!hint_verified) {
        auto seg0 = get_or_open_segment(0, true);
        if (!seg0) {
            control_.mark_corrupted(0, 0, 0, seg0.error_code());
            return seg0.status();
        }
        seg = seg0.value();
        seg_id = 0;
        offset = kSegmentHeaderSize;
        expected_seq = 0;
        prev_offset = 0;
    }

    CP_FAULT_POINT(RecoveryMidRepair);

    while (true) {
        auto slot = seg->inspect_slot(offset, expected_seq, config_.max_message_size, verify_crc);
        if (slot.kind == ReadRecordResult::Kind::Committed) {
            prev_offset = offset;
            offset = slot.next_offset;
            expected_seq = slot.sequence + 1;
            continue;
        }
        if (slot.kind == ReadRecordResult::Kind::Sealed) {
            auto next_seg_res = get_or_open_segment(slot.sealed.next_segment_id, true);
            if (!next_seg_res) {
                control_.mark_corrupted(seg_id, offset, expected_seq, next_seg_res.error_code());
                return next_seg_res.status();
            }
            if (next_seg_res.value()->base_sequence() != slot.sealed.next_base_sequence) {
                control_.mark_corrupted(slot.sealed.next_segment_id, 0,
                                        slot.sealed.next_base_sequence, ErrorCode::CorruptedData);
                return Status::Error(ErrorCode::CorruptedData,
                                     "recovery detected chained segment base_sequence mismatch");
            }
            seg = next_seg_res.value();
            seg_id = seg->segment_id();
            offset = kSegmentHeaderSize;
            prev_offset = 0;
            continue;
        }
        if (slot.kind == ReadRecordResult::Kind::NoData) {
            uint64_t raw = seg->load_state_acquire(offset);
            if (decode_state(raw) == RecordState::Writing) {
                seg->abort_write(offset);
            }
            break;
        }
        // Corrupted committed record or illegal slot state: DO NOT mark mutex consistent!
        control_.mark_corrupted(seg_id, offset, expected_seq, slot.error_code);
        return slot.to_error_status();
    }

    control_.store_tail_hints(seg_id, offset, expected_seq, prev_offset);
    if (config_.enable_sparse_index) {
        auto idx_path = indexes_dir_ / index_filename(seg_id);
        std::error_code ec;
        if (!std::filesystem::exists(idx_path, ec)) {
            auto idx_res = SparseIndex::rebuild_from_segment(
                indexes_dir_, queue_id_, *seg, config_.index_spacing,
                config_.max_message_size, verify_crc);
            if (idx_res.ok()) {
                std::unique_lock<std::shared_mutex> lk(seg_cache_mu_);
                idx_cache_[seg_id] = idx_res.value();
            }
        }
    }
    auto mc = control_.mark_consistent();
    if (!mc.ok()) {
        return mc;
    }
    metrics_.inc_lock_recoveries();
    return Status::Ok();
}

Status QueueImpl::acquire_write_lock_and_recover() {
    if (is_read_only()) {
        return Status::Error(ErrorCode::PermissionDenied, "queue is read-only");
    }
    if (control_.is_corrupted()) {
        return Status::Error(ErrorCode::CorruptedData,
                             "queue is marked corrupted; writes disabled");
    }
    bool owner_dead = false;
    auto st = control_.lock_write(owner_dead);
    if (!st.ok()) {
        return st;
    }
    if (owner_dead) {
        auto rec = recover_tail_after_owner_dead_locked();
        if (!rec.ok()) {
            // Intentionally unlock WITHOUT calling pthread_mutex_consistent -> ENOTRECOVERABLE!
            control_.unlock_write();
            return rec;
        }
    }
    if (control_.is_corrupted()) {
        control_.unlock_write();
        return Status::Error(ErrorCode::CorruptedData,
                             "queue is marked corrupted; writes disabled");
    }
    return Status::Ok();
}

Status QueueImpl::try_acquire_write_lock_and_recover(bool& out_acquired) {
    out_acquired = false;
    if (is_read_only()) [[unlikely]] {
        return Status::Error(ErrorCode::PermissionDenied, "queue is read-only");
    }
    if (control_.is_corrupted()) [[unlikely]] {
        return Status::Error(ErrorCode::CorruptedData,
                             "queue is marked corrupted; writes disabled");
    }
    bool owner_dead = false;
    auto st = control_.try_lock_write(out_acquired, owner_dead);
    if (!st.ok() || !out_acquired) {
        return st;
    }
    if (owner_dead) [[unlikely]] {
        auto rec = recover_tail_after_owner_dead_locked();
        if (!rec.ok()) {
            control_.unlock_write();
            out_acquired = false;
            return rec;
        }
    }
    if (control_.is_corrupted()) [[unlikely]] {
        control_.unlock_write();
        out_acquired = false;
        return Status::Error(ErrorCode::CorruptedData,
                             "queue is marked corrupted; writes disabled");
    }
    return Status::Ok();
}

void QueueImpl::release_write_lock() noexcept {
    control_.unlock_write();
}

Result<TailLocation> QueueImpl::current_tail_locked(
    std::shared_ptr<Segment>& appender_cached_seg) {
    const ControlBlock* cb = control_.block();
    SegmentId seg_id = cb->active_segment_id;
    uint64_t offset = cb->tail_offset;
    Sequence next_seq = cb->published_seq_end;
    uint64_t prev_off = cb->prev_record_offset;

    if (appender_cached_seg && appender_cached_seg->segment_id() == seg_id &&
        appender_cached_seg->writable()) {
        return TailLocation{seg_id, offset, next_seq, prev_off, appender_cached_seg};
    }

    auto seg_res = get_or_open_segment(seg_id, true);
    if (!seg_res) {
        return seg_res.status();
    }
    appender_cached_seg = seg_res.value();
    return TailLocation{seg_id, offset, next_seq, prev_off, appender_cached_seg};
}

Result<TailLocation> QueueImpl::ensure_space_for_record_locked(const TailLocation& tail,
                                                               size_t payload_len) {
    if (tail.segment->can_fit_record(tail.offset, payload_len)) {
        return tail;
    }

    const SegmentId next_id = tail.segment_id + 1;
    const Sequence next_base_seq = tail.next_sequence;

    // 1. Prepare and atomically rename new segment seg_<next_id>.cpq BEFORE sealing old segment!
    //    If preheater has a prefaulted candidate ready, adopt it with zero fallocate/mmap/faults!
    Result<std::shared_ptr<Segment>> new_seg_res = Status::Error(ErrorCode::IoError);
    std::filesystem::path preheated_idx_path;
    FileMapping preheated_idx_map;
    if (preheater_) {
        auto cand = preheater_->try_claim(next_id);
        if (cand.has_value()) {
            metrics_.inc_preheat_hits();
            preheated_idx_path = std::move(cand->idx_temp_path);
            preheated_idx_map = std::move(cand->idx_mapping);
            new_seg_res = Segment::adopt_preheated(
                segments_dir_, cand->temp_path, std::move(cand->mapping),
                queue_id_, next_id, next_base_seq, config_.segment_size, config_.sync_mode);
        } else {
            metrics_.inc_preheat_misses();
            new_seg_res = Segment::create_new(
                segments_dir_, queue_id_, next_id, next_base_seq,
                config_.segment_size, config_.sync_mode, false, nullptr);
        }
    } else {
        new_seg_res = Segment::create_new(
            segments_dir_, queue_id_, next_id, next_base_seq,
            config_.segment_size, config_.sync_mode, false, nullptr);
    }
    if (!new_seg_res) {
        if (!preheated_idx_path.empty()) {
            preheated_idx_map.reset();
            ::unlink(preheated_idx_path.c_str());
        }
        return new_seg_res.status();
    }
    auto new_seg = new_seg_res.value();

    CP_FAULT_POINT(RollAfterRenameBeforeSeal);

    // 2. Atomic seal point on old segment: readers follow Sealed -> next_id.
    auto seal_st = tail.segment->write_seal(tail.offset, next_id, next_base_seq);
    if (!seal_st.ok()) {
        return seal_st;
    }
    if (config_.sync_mode == SyncMode::FsyncSegment ||
        config_.sync_mode == SyncMode::FsyncEveryRecord) {
        auto s = tail.segment->sync_data();
        if (!s.ok()) {
            return Status::Error(ErrorCode::OutcomeUnknown,
                                 "old segment sealed in memory but fdatasync failed: " +
                                     s.to_string(),
                                 s.sys_errno, OutcomeCertainty::Unknown);
        }
    }

    CP_FAULT_POINT(RollAfterSealBeforeHint);

    // 3. Cache new segment, record immutable seal boundary, create auxiliary sparse index, update hint.
    cache_segment(new_seg);
    {
        std::unique_lock<std::shared_mutex> lk(seg_cache_mu_);
        sealed_next_base_cache_[tail.segment_id] = next_base_seq;
    }
    if (config_.enable_sparse_index) {
        Result<std::shared_ptr<SparseIndex>> idx_res = Status::Error(ErrorCode::IoError);
        if (!preheated_idx_path.empty() && preheated_idx_map.valid()) {
            idx_res = SparseIndex::adopt_preheated(
                indexes_dir_, preheated_idx_path, std::move(preheated_idx_map),
                queue_id_, next_id, next_base_seq, config_.segment_size, config_.index_spacing);
        } else {
            idx_res = SparseIndex::create_new(
                indexes_dir_, queue_id_, next_id, next_base_seq,
                config_.segment_size, config_.index_spacing);
        }
        if (idx_res.ok()) {
            std::unique_lock<std::shared_mutex> lk(seg_cache_mu_);
            idx_cache_[next_id] = idx_res.value();
        }
    } else if (!preheated_idx_path.empty()) {
        preheated_idx_map.reset();
        ::unlink(preheated_idx_path.c_str());
    }

    control_.store_tail_hints(next_id, kSegmentHeaderSize, next_base_seq, 0);
    metrics_.inc_segment_rolls();

    return TailLocation{next_id, kSegmentHeaderSize, next_base_seq, 0, new_seg};
}

Result<TailLocation> QueueImpl::locate_sequence_lockfree(Sequence target_sequence) {
    const bool verify_crc = (config_.checksum_mode == ChecksumMode::Crc32c);
    const uint64_t max_len = config_.max_message_size;

    SegmentId seg_id = 0;
    while (true) {
        auto seg_res = get_or_open_segment(seg_id, false);
        if (!seg_res) {
            return seg_res.status();
        }
        auto seg = seg_res.value();
        if (target_sequence < seg->base_sequence()) {
            return Status::Error(ErrorCode::CorruptedData,
                                 "segment base_sequence order violation");
        }

        // Fast check: if we already cached this segment's immutable sealed end boundary, skip straight!
        std::optional<Sequence> cached_next_base;
        {
            std::shared_lock<std::shared_mutex> lk(seg_cache_mu_);
            auto it = sealed_next_base_cache_.find(seg_id);
            if (it != sealed_next_base_cache_.end()) {
                cached_next_base = it->second;
            }
        }
        if (cached_next_base.has_value() && target_sequence >= *cached_next_base) {
            seg_id += 1;
            continue;
        }

        // Starting point within seg: try verified sparse index anchor <= target_sequence.
        uint64_t scan_off = kSegmentHeaderSize;
        Sequence scan_seq = seg->base_sequence();
        uint64_t prev_off = 0;

        if (config_.enable_sparse_index && target_sequence > seg->base_sequence()) {
            bool used_index = false;
            auto idx = get_or_open_index(*seg, false);
            if (idx) {
                auto anchor = idx->lookup_floor(target_sequence);
                if (anchor.has_value() && anchor->sequence >= seg->base_sequence() &&
                    anchor->sequence <= target_sequence) {
                    // Strictly verify anchor lands on a real committed record boundary!
                    auto check = seg->verify_committed_at(
                        anchor->offset, anchor->sequence, max_len, verify_crc);
                    if (check.kind == ReadRecordResult::Kind::Committed) {
                        scan_off = anchor->offset;
                        scan_seq = anchor->sequence;
                        used_index = true;
                        metrics_.inc_index_hits();
                    }
                }
            }
            if (!used_index) {
                metrics_.inc_index_fallbacks();
            }
        }

        while (true) {
            if (scan_seq == target_sequence) {
                // If target_sequence sits on a Sealed slot, target_sequence is actually the first
                // record of the next segment (offset 4096)!
                auto probe = seg->inspect_slot(scan_off, target_sequence, max_len, false);
                if (probe.kind == ReadRecordResult::Kind::Sealed) {
                    {
                        std::unique_lock<std::shared_mutex> lk(seg_cache_mu_);
                        sealed_next_base_cache_[seg_id] = probe.sealed.next_base_sequence;
                    }
                    auto next_seg = get_or_open_segment(probe.sealed.next_segment_id, false);
                    if (!next_seg) {
                        return next_seg.status();
                    }
                    if (next_seg.value()->base_sequence() != probe.sealed.next_base_sequence) {
                        return Status::Error(ErrorCode::CorruptedData,
                                             "chained segment base_sequence mismatch");
                    }
                    return TailLocation{next_seg.value()->segment_id(), kSegmentHeaderSize,
                                        target_sequence, 0, next_seg.value()};
                }
                if (probe.kind == ReadRecordResult::Kind::Corrupted) {
                    return probe.to_error_status();
                }
                return TailLocation{seg_id, scan_off, target_sequence, prev_off, seg};
            }

            auto slot = seg->inspect_slot(scan_off, scan_seq, max_len, verify_crc);
            if (slot.kind == ReadRecordResult::Kind::Committed) {
                prev_off = scan_off;
                scan_off = slot.next_offset;
                scan_seq = slot.sequence + 1;
                continue;
            }
            if (slot.kind == ReadRecordResult::Kind::Sealed) {
                {
                    std::unique_lock<std::shared_mutex> lk(seg_cache_mu_);
                    sealed_next_base_cache_[seg_id] = slot.sealed.next_base_sequence;
                }
                seg_id = slot.sealed.next_segment_id;
                break;  // Continue outer loop in next segment
            }
            if (slot.kind == ReadRecordResult::Kind::NoData) {
                return Status::Error(ErrorCode::OutOfRange,
                                     "target sequence " + std::to_string(target_sequence) +
                                         " exceeds committed tail " + std::to_string(scan_seq));
            }
            return slot.to_error_status();
        }
    }
}

Result<TailLocation> QueueImpl::scan_committed_tail_lockfree() {
    const bool verify_crc = (config_.checksum_mode == ChecksumMode::Crc32c);
    SegmentId seg_id = 0;
    uint64_t offset = kSegmentHeaderSize;
    Sequence expected_seq = 0;
    uint64_t prev_offset = 0;

    if (control_.valid()) {
        const ControlBlock* cb = control_.block();
        // Start from control hint if verified; otherwise fall back to seg 0.
        SegmentId h_seg = std::atomic_ref<uint64_t>(const_cast<uint64_t&>(cb->active_segment_id))
                              .load(std::memory_order_acquire);
        uint64_t h_off = std::atomic_ref<uint64_t>(const_cast<uint64_t&>(cb->tail_offset))
                             .load(std::memory_order_acquire);
        Sequence h_seq = std::atomic_ref<uint64_t>(const_cast<uint64_t&>(cb->published_seq_end))
                             .load(std::memory_order_acquire);
        uint64_t h_prev = std::atomic_ref<uint64_t>(const_cast<uint64_t&>(cb->prev_record_offset))
                              .load(std::memory_order_acquire);

        auto seg_res = get_or_open_segment(h_seg, false);
        if (seg_res.ok()) {
            auto s = seg_res.value();
            if (h_off == kSegmentHeaderSize && h_prev == 0 && s->base_sequence() == h_seq) {
                seg_id = h_seg;
                offset = h_off;
                expected_seq = h_seq;
                prev_offset = h_prev;
            } else if (h_prev >= kSegmentHeaderSize && h_prev < h_off &&
                       h_seq > s->base_sequence()) {
                auto chk = s->verify_committed_at(h_prev, h_seq - 1,
                                                  config_.max_message_size, false);
                if (chk.kind == ReadRecordResult::Kind::Committed && chk.next_offset == h_off) {
                    seg_id = h_seg;
                    offset = h_off;
                    expected_seq = h_seq;
                    prev_offset = h_prev;
                }
            }
        }
    }

    auto seg_res = get_or_open_segment(seg_id, false);
    if (!seg_res) {
        return seg_res.status();
    }
    auto seg = seg_res.value();

    while (true) {
        auto slot = seg->inspect_slot(offset, expected_seq, config_.max_message_size, verify_crc);
        if (slot.kind == ReadRecordResult::Kind::Committed) {
            prev_offset = offset;
            offset = slot.next_offset;
            expected_seq = slot.sequence + 1;
            continue;
        }
        if (slot.kind == ReadRecordResult::Kind::Sealed) {
            auto next_res = get_or_open_segment(slot.sealed.next_segment_id, false);
            if (!next_res) {
                return next_res.status();
            }
            seg = next_res.value();
            seg_id = seg->segment_id();
            offset = kSegmentHeaderSize;
            prev_offset = 0;
            continue;
        }
        if (slot.kind == ReadRecordResult::Kind::NoData) {
            break;
        }
        return slot.to_error_status();
    }

    return TailLocation{seg_id, offset, expected_seq, prev_offset, seg};
}

Sequence QueueImpl::tail_sequence() const noexcept {
    if (control_.valid()) {
        return control_.load_published_seq_end();
    }
    auto* self = const_cast<QueueImpl*>(this);
    auto res = self->scan_committed_tail_lockfree();
    return res.ok() ? res.value().next_sequence : 0;
}

Status QueueImpl::flush() {
    if (is_read_only()) {
        return Status::Error(ErrorCode::PermissionDenied, "cannot flush read-only queue");
    }
    std::vector<std::shared_ptr<Segment>> segs;
    {
        std::shared_lock<std::shared_mutex> lk(seg_cache_mu_);
        segs.reserve(seg_cache_.size());
        for (const auto& [id, seg] : seg_cache_) {
            segs.push_back(seg);
        }
    }
    for (const auto& seg : segs) {
        auto st = seg->sync_data();
        if (!st.ok()) {
            return st;
        }
    }
    return Status::Ok();
}

Status QueueImpl::rebuild_index(SegmentId segment_id) {
    if (is_read_only()) {
        return Status::Error(ErrorCode::PermissionDenied, "cannot rebuild index on read-only queue");
    }
    auto seg_res = get_or_open_segment(segment_id, false);
    if (!seg_res) {
        return seg_res.status();
    }
    const bool verify_crc = (config_.checksum_mode == ChecksumMode::Crc32c);
    auto idx_res = SparseIndex::rebuild_from_segment(
        indexes_dir_, queue_id_, *seg_res.value(), config_.index_spacing,
        config_.max_message_size, verify_crc);
    if (!idx_res) {
        return idx_res.status();
    }
    {
        std::unique_lock<std::shared_mutex> lk(seg_cache_mu_);
        idx_cache_[segment_id] = idx_res.value();
    }
    return Status::Ok();
}

Status QueueImpl::rebuild_all_indexes() {
    if (is_read_only()) {
        return Status::Error(ErrorCode::PermissionDenied,
                             "cannot rebuild indexes on read-only queue");
    }
    auto tail_res = scan_committed_tail_lockfree();
    if (!tail_res) {
        return tail_res.status();
    }
    const SegmentId last_seg = tail_res.value().segment_id;
    for (SegmentId id = 0; id <= last_seg; ++id) {
        auto st = rebuild_index(id);
        if (!st.ok()) {
            return st;
        }
    }
    return Status::Ok();
}

}  // namespace chroniclepulse::detail

namespace chroniclepulse {

Queue::Queue(std::shared_ptr<detail::QueueImpl> impl) : impl_(std::move(impl)) {}
Queue::Queue(Queue&& other) noexcept = default;
Queue& Queue::operator=(Queue&& other) noexcept = default;
Queue::~Queue() = default;

Result<Queue> Queue::open(const std::filesystem::path& dir, const QueueConfig& config) {
    auto res = detail::QueueImpl::open(dir, config);
    if (!res) {
        return res.status();
    }
    return Queue(std::move(res.value()));
}

Result<Appender> Queue::create_appender() {
    if (!impl_) {
        return Status::Error(ErrorCode::InvalidArgument, "queue is closed");
    }
    if (impl_->is_read_only()) {
        return Status::Error(ErrorCode::PermissionDenied,
                             "cannot create appender on read-only queue");
    }
    impl_->ensure_preheater_started();
    return Appender(impl_);
}

Result<Tailer> Queue::subscribe(const SubscribeOptions& options) {
    if (!impl_) {
        return Status::Error(ErrorCode::InvalidArgument, "queue is closed");
    }

    struct RawTailerStateGuard {
        detail::TailerState* ptr = nullptr;
        ~RawTailerStateGuard() {
            if (ptr != nullptr) {
                ptr->release_owner();
            }
        }
        detail::TailerState* release() noexcept {
            auto* p = ptr;
            ptr = nullptr;
            return p;
        }
    };

    RawTailerStateGuard guard{new detail::TailerState(impl_.get())};
    auto* state = guard.ptr;
    state->wait_strategy = WaitStrategy(options.wait_strategy);

    if (options.name.has_value()) {
        if (impl_->is_read_only()) {
            return Status::Error(ErrorCode::PermissionDenied,
                                 "named subscription requires write permission (never downgraded to anonymous)");
        }
        const std::string& sub_name = *options.name;
        if (!detail::validate_subscription_name(sub_name)) {
            return Status::Error(ErrorCode::InvalidArgument,
                                 "invalid subscription name: must be 1..64 chars of [A-Za-z0-9._-] and not '.' or '..'");
        }

        // Acquire exclusive non-blocking holder lock for this subscription name.
        auto lock_path = impl_->subscriptions_dir() / detail::subscription_lock_filename(sub_name);
        auto lock_res = detail::FlockGuard::lock_exclusive(lock_path, true);
        if (!lock_res) {
            return lock_res.status();
        }
        state->is_named = true;
        state->name = sub_name;
        state->named_lock = std::move(lock_res.value());

        // Clean any leftover temp files from a previously crashed checkpoint save.
        detail::CheckpointStore::cleanup_temp_files(impl_->subscriptions_dir(), sub_name);

        auto ckpt_res = detail::CheckpointStore::load(
            impl_->subscriptions_dir(), sub_name, impl_->queue_id());
        if (ckpt_res.ok()) {
            if (options.named_policy == NamedOpenPolicy::CreateNew) {
                return Status::Error(ErrorCode::AlreadyExists,
                                     "named subscription already exists: " + sub_name);
            }
            const Sequence saved_seq = ckpt_res.value().next_sequence;
            auto loc = impl_->locate_sequence_lockfree(saved_seq);
            if (!loc) {
                return loc.status();
            }

            if (options.strict_start_match) {
                Sequence requested_seq = 0;
                if (options.start_position.kind == StartPositionKind::Earliest) {
                    requested_seq = 0;
                } else if (options.start_position.kind == StartPositionKind::AtSequence) {
                    requested_seq = options.start_position.sequence;
                } else {
                    auto tail = impl_->scan_committed_tail_lockfree();
                    if (!tail) {
                        return tail.status();
                    }
                    requested_seq = tail.value().next_sequence;
                }
                if (requested_seq != saved_seq) {
                    return Status::Error(ErrorCode::ConfigMismatch,
                                         "named subscription '" + sub_name +
                                             "' checkpoint (" + std::to_string(saved_seq) +
                                             ") conflicts with explicit start position (" +
                                             std::to_string(requested_seq) + ")");
                }
            }

            state->current_segment_id = loc.value().segment_id;
            state->current_offset = loc.value().offset;
            state->next_sequence = saved_seq;
            state->cached_segment = loc.value().segment;
            state->checkpoint_generation = ckpt_res.value().generation;
            state->last_checkpointed = saved_seq;
            return Tailer(impl_, guard.release());
        }

        if (ckpt_res.error_code() != ErrorCode::NotFound) {
            // CorruptedCheckpoint, QueueIdMismatch, PermissionDenied, IoError -> NEVER reset to 0!
            return ckpt_res.status();
        }

        // Checkpoint does not exist yet:
        if (options.named_policy == NamedOpenPolicy::ResumeOnly) {
            return Status::Error(ErrorCode::NotFound,
                                 "named subscription not found (ResumeOnly): " + sub_name);
        }

        // Resolve initial start position and persist initial checkpoint BEFORE returning!
        Result<detail::TailLocation> loc = Status::Error(ErrorCode::InvalidArgument);
        if (options.start_position.kind == StartPositionKind::Earliest) {
            auto seg0 = impl_->get_or_open_segment(0, false);
            if (!seg0) {
                return seg0.status();
            }
            loc = detail::TailLocation{0, kSegmentHeaderSize, 0, 0, seg0.value()};
        } else if (options.start_position.kind == StartPositionKind::Latest) {
            loc = impl_->scan_committed_tail_lockfree();
        } else {
            loc = impl_->locate_sequence_lockfree(options.start_position.sequence);
        }
        if (!loc) {
            return loc.status();
        }

        const Sequence init_seq = loc.value().next_sequence;
        auto save_st = detail::CheckpointStore::save(
            impl_->subscriptions_dir(), sub_name, impl_->queue_id(), init_seq, 1);
        if (!save_st.ok()) {
            return save_st;
        }
        impl_->metrics().inc_checkpoint_saves();

        state->current_segment_id = loc.value().segment_id;
        state->current_offset = loc.value().offset;
        state->next_sequence = init_seq;
        state->cached_segment = loc.value().segment;
        state->checkpoint_generation = 1;
        state->last_checkpointed = init_seq;
        return Tailer(impl_, guard.release());
    }

    // Anonymous subscription
    state->is_named = false;
    if (options.start_position.kind == StartPositionKind::Earliest) {
        auto seg0 = impl_->get_or_open_segment(0, false);
        if (!seg0) {
            return seg0.status();
        }
        state->current_segment_id = 0;
        state->current_offset = kSegmentHeaderSize;
        state->next_sequence = 0;
        state->cached_segment = seg0.value();
    } else if (options.start_position.kind == StartPositionKind::Latest) {
        auto tail = impl_->scan_committed_tail_lockfree();
        if (!tail) {
            return tail.status();
        }
        state->current_segment_id = tail.value().segment_id;
        state->current_offset = tail.value().offset;
        state->next_sequence = tail.value().next_sequence;
        state->cached_segment = tail.value().segment;
    } else {
        auto loc = impl_->locate_sequence_lockfree(options.start_position.sequence);
        if (!loc) {
            return loc.status();
        }
        state->current_segment_id = loc.value().segment_id;
        state->current_offset = loc.value().offset;
        state->next_sequence = loc.value().next_sequence;
        state->cached_segment = loc.value().segment;
    }

    return Tailer(impl_, guard.release());
}

void Queue::close() noexcept {
    if (impl_) {
        impl_->close();
        impl_.reset();
    }
}

QueueId Queue::queue_id() const noexcept {
    return impl_ ? impl_->queue_id() : QueueId{};
}

const std::filesystem::path& Queue::directory() const noexcept {
    static const std::filesystem::path kEmpty;
    return impl_ ? impl_->directory() : kEmpty;
}

const QueueConfig& Queue::config() const noexcept {
    static const QueueConfig kDefault{};
    return impl_ ? impl_->config() : kDefault;
}

bool Queue::is_read_only() const noexcept {
    return impl_ ? impl_->is_read_only() : true;
}

Sequence Queue::tail_sequence() const noexcept {
    return impl_ ? impl_->tail_sequence() : 0;
}

std::optional<Sequence> Queue::last_sequence() const noexcept {
    if (!impl_) {
        return std::nullopt;
    }
    Sequence end = impl_->tail_sequence();
    if (end == 0) {
        return std::nullopt;
    }
    return end - 1;
}

Status Queue::flush() {
    if (!impl_) {
        return Status::Error(ErrorCode::InvalidArgument, "queue is closed");
    }
    return impl_->flush();
}

Status Queue::rebuild_index(SegmentId segment_id) {
    if (!impl_) {
        return Status::Error(ErrorCode::InvalidArgument, "queue is closed");
    }
    return impl_->rebuild_index(segment_id);
}

Status Queue::rebuild_all_indexes() {
    if (!impl_) {
        return Status::Error(ErrorCode::InvalidArgument, "queue is closed");
    }
    return impl_->rebuild_all_indexes();
}

MetricsSnapshot Queue::metrics() const noexcept {
    return impl_ ? impl_->metrics().snapshot() : MetricsSnapshot{};
}

}  // namespace chroniclepulse
