#pragma once

#include "chroniclepulse/config.hpp"
#include "chroniclepulse/types.hpp"
#include "chroniclepulse/version.hpp"
#include "storage/crc32c.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <pthread.h>

#if defined(__SSE4_2__) && (defined(__x86_64__) || defined(_M_X64))
#include <nmmintrin.h>
#endif

namespace chroniclepulse::detail {

inline constexpr char kQueueMetaMagic[8] = {'C', 'P', 'Q', 'M', 'E', 'T', 'A', '\0'};
inline constexpr char kSegmentMagic[8] = {'C', 'P', 'Q', 'S', 'E', 'G', '1', '\0'};
inline constexpr char kControlMagic[8] = {'C', 'P', 'Q', 'C', 'T', 'R', 'L', '\0'};
inline constexpr char kIndexMagic[8] = {'C', 'P', 'Q', 'I', 'D', 'X', '1', '\0'};
inline constexpr char kCheckpointMagic[8] = {'C', 'P', 'Q', 'C', 'K', 'P', 'T', '\0'};

enum class RecordState : uint8_t {
    Empty = 0x0,
    Writing = 0x1,
    Committed = 0x2,
    Sealed = 0x3,
};

inline constexpr uint8_t kRecordFlagHasCrc32c = 0x1U;
inline constexpr uint64_t kStateShift = 60U;
inline constexpr uint64_t kFlagsShift = 56U;
inline constexpr uint64_t kLengthMask = (1ULL << 56U) - 1ULL;

[[nodiscard]] constexpr uint64_t make_state_word(RecordState state,
                                                 uint8_t flags,
                                                 uint64_t payload_len) noexcept {
    return (static_cast<uint64_t>(state) << kStateShift) |
           ((static_cast<uint64_t>(flags) & 0xFU) << kFlagsShift) |
           (payload_len & kLengthMask);
}

[[nodiscard]] constexpr uint8_t decode_state_raw(uint64_t word) noexcept {
    return static_cast<uint8_t>((word >> kStateShift) & 0xFU);
}

[[nodiscard]] constexpr bool is_valid_state_raw(uint8_t raw) noexcept {
    return raw <= static_cast<uint8_t>(RecordState::Sealed);
}

[[nodiscard]] constexpr RecordState decode_state(uint64_t word) noexcept {
    return static_cast<RecordState>(decode_state_raw(word));
}

[[nodiscard]] constexpr uint8_t decode_flags(uint64_t word) noexcept {
    return static_cast<uint8_t>((word >> kFlagsShift) & 0xFU);
}

[[nodiscard]] constexpr uint64_t decode_payload_length(uint64_t word) noexcept {
    return word & kLengthMask;
}

[[nodiscard]] constexpr bool align_up_checked(uint64_t value,
                                              uint64_t alignment,
                                              uint64_t& out) noexcept {
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
        return false;
    }
    if (value > std::numeric_limits<uint64_t>::max() - (alignment - 1)) {
        return false;
    }
    out = (value + (alignment - 1)) & ~(alignment - 1);
    return true;
}

[[nodiscard]] constexpr bool record_total_size_checked(uint64_t payload_len,
                                                       uint64_t& out_padded_len,
                                                       uint64_t& out_total_size) noexcept {
    if (payload_len > kLengthMask) {
        return false;
    }
    if (!align_up_checked(payload_len, kRecordAlignment, out_padded_len)) {
        return false;
    }
    if (out_padded_len > std::numeric_limits<uint64_t>::max() - kRecordHeaderSize) {
        return false;
    }
    out_total_size = kRecordHeaderSize + out_padded_len;
    return true;
}

[[nodiscard]] constexpr bool validate_queue_geometry(uint64_t segment_size,
                                                     uint64_t max_message_size,
                                                     uint32_t index_spacing) noexcept {
    if (index_spacing == 0) {
        return false;
    }
    if (segment_size < kMinSegmentSize || (segment_size % kPageSize) != 0) {
        return false;
    }
    uint64_t padded = 0;
    uint64_t total = 0;
    if (!record_total_size_checked(max_message_size, padded, total)) {
        return false;
    }
    if (total > segment_size - kSegmentHeaderSize) {
        return false;
    }
    const uint64_t remaining = segment_size - kSegmentHeaderSize - total;
    return remaining >= kSealReserveSize;
}

struct alignas(8) QueueMetaFile {
    char magic[8];
    uint32_t format_version;
    uint32_t endian_marker;
    uint32_t header_size;
    uint32_t checksum_type;
    uint8_t queue_id[16];
    uint64_t segment_size;
    uint64_t max_message_size;
    uint32_t record_alignment;
    uint32_t index_spacing;
    uint64_t created_time_ns;
    uint8_t reserved[4020];
    uint32_t header_crc32c;
};
static_assert(sizeof(QueueMetaFile) == 4096);
static_assert(offsetof(QueueMetaFile, header_crc32c) == 4092);

struct alignas(8) SegmentHeader {
    char magic[8];
    uint32_t format_version;
    uint32_t header_size;
    uint8_t queue_id[16];
    uint64_t segment_id;
    uint64_t base_sequence;
    uint64_t segment_capacity;
    uint32_t flags;
    uint32_t header_crc32c;
    uint8_t reserved[4032];
};
static_assert(sizeof(SegmentHeader) == 4096);
static_assert(offsetof(SegmentHeader, header_crc32c) == 60);

struct alignas(8) RecordHeader {
    uint64_t state_word;
    uint64_t sequence;
    uint32_t payload_crc32c;
    uint32_t header_crc32c;
    uint64_t aux;
};
static_assert(sizeof(RecordHeader) == 32);
static_assert(offsetof(RecordHeader, state_word) == 0);
static_assert(offsetof(RecordHeader, sequence) == 8);
static_assert(offsetof(RecordHeader, payload_crc32c) == 16);
static_assert(offsetof(RecordHeader, header_crc32c) == 20);
static_assert(offsetof(RecordHeader, aux) == 24);

struct alignas(8) SparseIndexHeader {
    char magic[8];
    uint32_t format_version;
    uint32_t index_spacing;
    uint8_t queue_id[16];
    uint64_t segment_id;
    uint64_t base_sequence;
    uint32_t header_crc32c;
    uint8_t reserved[12];
};
static_assert(sizeof(SparseIndexHeader) == 64);

struct alignas(8) SparseIndexEntry {
    uint64_t expected_seq;
    uint64_t offset;
};
static_assert(sizeof(SparseIndexEntry) == 16);

struct alignas(8) CheckpointFile {
    char magic[8];
    uint32_t format_version;
    uint32_t name_len;
    uint8_t queue_id[16];
    uint64_t next_sequence;
    uint64_t generation;
    uint64_t saved_time_ns;
    char name[64];
    uint32_t reserved;
    uint32_t crc32c;
};
static_assert(sizeof(CheckpointFile) == 128);
static_assert(offsetof(CheckpointFile, crc32c) == 124);

inline constexpr size_t kMaxIpcFcSlots = 5;
inline constexpr size_t kIpcFcMaxInlineBytes = 576;
inline constexpr size_t kIpcFcMaxBatchItems = 8;
inline constexpr size_t kIpcFcBatchHeaderBytes = kIpcFcMaxBatchItems * sizeof(uint32_t);
inline constexpr size_t kIpcFcMaxBatchPayloadBytes =
    kIpcFcMaxInlineBytes - kIpcFcBatchHeaderBytes;
inline constexpr uint32_t kIpcFcFlagUseCrc = 1U << 0U;
inline constexpr uint32_t kIpcFcFlagFsyncEveryRecord = 1U << 1U;
inline constexpr uint32_t kIpcFcFlagBatch = 1U << 2U;

enum class IpcFcState : uint32_t {
    Idle = 0,
    Pending = 1,
    // Value 2 (legacy Claimed) intentionally unused in P05 Lock-Owned Zero-CAS protocol.
    Done = 3,
    Fallback = 4,
    SyncError = 5,
};

struct alignas(64) IpcFcHeader {
    uint32_t active_slots_mask;
    uint32_t ipc_writer_count;
    uint32_t combiner_epoch;
    uint32_t reserved0;
    uint8_t pad[48];
};
static_assert(sizeof(IpcFcHeader) == 64);

struct alignas(64) IpcFcSlot {
    // Cache line 0 (64 B): Peer -> Combiner request metadata + state.
    // Combiner NEVER writes CL0 until final Done/Fallback/SyncError release store!
    uint32_t state;
    uint32_t req_gen;
    uint32_t payload_len;
    uint32_t precomputed_crc;
    uint32_t flags;
    int32_t owner_pid;
    uint16_t item_count;
    uint16_t reserved0;
    uint16_t item_lens[kIpcFcMaxBatchItems];
    uint8_t pad0[20];

    // Cache line 1 (64 B): Combiner -> Peer result metadata (isolated from CL0).
    // Peer NEVER writes CL1; reads CL1 only after observing state == Done/SyncError!
    alignas(64) uint64_t result_seq;
    uint64_t result_seg_id;
    uint64_t result_offset;
    uint32_t result_gen;
    uint32_t result_count;
    int32_t sync_errno;
    uint32_t reserved1;
    uint8_t pad1[24];

    // Cache lines 2..10 (576 B): self-contained inline payload staging.
    // - Single append (item_count == 1): payload[0 .. payload_len)
    // - Batch append (kIpcFcFlagBatch): payload[0..31] = uint32_t item_crcs[8],
    //   payload[32..575] = concatenated item payloads (<= 544 B, fits b=8 x 64 B!)
    alignas(64) uint8_t payload[kIpcFcMaxInlineBytes];
};
static_assert(sizeof(IpcFcSlot) == 704);
static_assert(offsetof(IpcFcSlot, result_seq) == 64);
static_assert(offsetof(IpcFcSlot, payload) == 128);

struct alignas(64) ControlBlock {
    // Cache line 0: identity & health
    char magic[8];
    uint32_t format_version;
    uint32_t initialized;
    uint64_t boot_epoch;
    uint8_t queue_id[16];
    uint32_t corrupted;
    uint32_t exclusive_writer_active;
    uint8_t pad0[16];

    // Cache lines 1-2: process-shared robust write mutex + TTAS busy indicator
    alignas(64) pthread_mutex_t write_mutex;
    int32_t last_owner_pid;
    uint32_t recovery_count;
    uint32_t lock_busy;
    uint8_t pad1[128 - sizeof(pthread_mutex_t) - 12];

    // Cache line 3: published tail hints (monotonically updated under write lock)
    alignas(64) uint64_t published_seq_end;
    uint64_t active_segment_id;
    uint64_t tail_offset;
    uint64_t prev_record_offset;
    uint64_t hint_epoch;
    uint8_t pad3[24];

    // Cache line 4: cross-process futex wait/notify channel + asymmetric membarrier flag
    alignas(64) uint32_t notify_seq;
    uint32_t waiter_count;
    uint32_t exclusive_membarrier_active;
    uint8_t pad4[52];

    // Cache lines 5-6: preheater handoff slot
    alignas(64) uint32_t preheat_state;     // 0=Idle, 1=Preparing, 2=Ready
    int32_t preheat_owner_pid;
    uint64_t preheated_segment_id;
    char preheated_filename[64];
    uint8_t pad5[48];

    // Cache line 7: corruption diagnostics
    alignas(64) uint64_t corrupted_segment_id;
    uint64_t corrupted_offset;
    uint64_t corrupted_seq;
    uint32_t corrupted_error;
    uint32_t reserved7;
    uint8_t pad7[32];

    // Cache line 8: cross-process Flat Combining header (offsets 512..575)
    alignas(64) IpcFcHeader ipc_fc_header;

    // Cache lines 9..63: 5 split-CL cross-process Flat Combining slots (offsets 576..4095)
    alignas(64) IpcFcSlot ipc_fc_slots[kMaxIpcFcSlots];
};
static_assert(sizeof(ControlBlock) == 4096);
static_assert(offsetof(ControlBlock, write_mutex) == 64);
static_assert(offsetof(ControlBlock, published_seq_end) == 192);
static_assert(offsetof(ControlBlock, notify_seq) == 256);
static_assert(offsetof(ControlBlock, preheat_state) == 320);
static_assert(offsetof(ControlBlock, corrupted_segment_id) == 448);
static_assert(offsetof(ControlBlock, ipc_fc_header) == 512);
static_assert(offsetof(ControlBlock, ipc_fc_slots) == 576);

[[nodiscard]] inline uint32_t compute_record_header_crc(uint64_t state_word,
                                                        uint64_t sequence,
                                                        uint32_t payload_crc,
                                                        uint64_t aux) noexcept {
#if defined(__SSE4_2__) && (defined(__x86_64__) || defined(_M_X64))
    uint64_t crc = 0xFFFFFFFFULL;
    crc = _mm_crc32_u64(crc, state_word);
    crc = _mm_crc32_u64(crc, sequence);
    crc = _mm_crc32_u32(static_cast<uint32_t>(crc), payload_crc);
    crc = _mm_crc32_u64(crc, aux);
    return static_cast<uint32_t>(~crc);
#else
    return crc32c_record_header_slow(state_word, sequence, payload_crc, aux);
#endif
}

[[nodiscard]] inline uint32_t compute_queue_meta_crc(const QueueMetaFile& meta) noexcept {
    return crc32c(&meta, offsetof(QueueMetaFile, header_crc32c));
}

[[nodiscard]] inline uint32_t compute_segment_header_crc(const SegmentHeader& hdr) noexcept {
    return crc32c(&hdr, offsetof(SegmentHeader, header_crc32c));
}

[[nodiscard]] inline uint32_t compute_index_header_crc(const SparseIndexHeader& hdr) noexcept {
    return crc32c(&hdr, offsetof(SparseIndexHeader, header_crc32c));
}

[[nodiscard]] inline uint32_t compute_checkpoint_crc(const CheckpointFile& ckpt) noexcept {
    return crc32c(&ckpt, offsetof(CheckpointFile, crc32c));
}

}  // namespace chroniclepulse::detail
