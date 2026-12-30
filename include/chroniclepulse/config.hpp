#pragma once

#include "chroniclepulse/types.hpp"
#include "chroniclepulse/version.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace chroniclepulse {

enum class OpenMode : uint8_t {
    CreateOrOpen = 0,
    CreateNew = 1,
    OpenExisting = 2,
    ReadOnly = 3,
};

enum class ChecksumMode : uint32_t {
    None = 0,
    Crc32c = 1,
};

enum class SyncMode : uint8_t {
    None = 0,              // Page-cache visibility (process crash safe, no fsync on append)
    FsyncSegment = 1,      // fsync metadata, new segment, directory on segment roll
    FsyncEveryRecord = 2,  // fdatasync after every committed record
};

enum class WaitStrategyType : uint8_t {
    BusySpin = 0,
    Yield = 1,
    Hybrid = 2,
    Futex = 3,
};

struct WaitStrategyConfig {
    WaitStrategyType type = WaitStrategyType::Hybrid;
    uint32_t spin_iterations = 100;
    uint32_t yield_iterations = 12;          // WAITPKG: 4x C0.1 (100k cyc) + 8x C0.2 (100k cyc) (~324us)
    uint32_t futex_timeout_us = 0;           // 0 = adaptive keep-warm -> unbounded deep sleep; >0 = static cap
    uint32_t futex_keepwarm_window_ms = 50;  // Keep core in shallow C1E for 50ms after activity (0 = immediate deep sleep)
    uint32_t futex_keepwarm_interval_us = 500;  // <600us C6 target residency on Alder Lake+ (prevents C6/C8/C10 exit spikes)
};

struct PreheaterConfig {
    bool enabled = false;
    double trigger_ratio = 0.70;     // Prepare next segment when current segment reaches 70%
    bool prefault_pages = true;      // Zero-touch pages to eliminate minor page faults
    uint32_t poll_interval_us = 200; // Background check cadence when idle
};

struct BatchOptions {
    size_t max_messages = 1024;
    size_t max_bytes = 4ULL * 1024ULL * 1024ULL;
};

struct QueueConfig {
    OpenMode open_mode = OpenMode::CreateOrOpen;
    uint64_t segment_size = kDefaultSegmentSize;
    uint64_t max_message_size = kDefaultMaxMessageSize;
    uint32_t index_spacing = kDefaultIndexSpacing;
    ChecksumMode checksum_mode = ChecksumMode::Crc32c;
    SyncMode sync_mode = SyncMode::None;
    PreheaterConfig preheater{};
    bool verify_config_on_open = true; // Reject mismatched segment_size/max_message_size/checksum on existing queue
    bool allow_tmpfs = true;           // Local tmpfs (e.g. /dev/shm) allowed; remote FS always rejected
    bool enable_sparse_index = true;
};

enum class StartPositionKind : uint8_t {
    Earliest = 0,
    Latest = 1,
    AtSequence = 2,
};

struct StartPosition {
    StartPositionKind kind = StartPositionKind::Earliest;
    Sequence sequence = 0;

    [[nodiscard]] static StartPosition Earliest() noexcept {
        return StartPosition{StartPositionKind::Earliest, 0};
    }
    [[nodiscard]] static StartPosition Latest() noexcept {
        return StartPosition{StartPositionKind::Latest, 0};
    }
    [[nodiscard]] static StartPosition AtSequence(Sequence seq) noexcept {
        return StartPosition{StartPositionKind::AtSequence, seq};
    }
};

enum class NamedOpenPolicy : uint8_t {
    CreateOrResume = 0, // Resume if checkpoint exists; otherwise create with start_position and save immediately
    ResumeOnly = 1,     // Fail with NotFound if checkpoint does not exist
    CreateNew = 2,      // Fail with AlreadyExists if checkpoint already exists
};

struct SubscribeOptions {
    std::optional<std::string> name;  // std::nullopt => anonymous subscription
    StartPosition start_position = StartPosition::Earliest();
    NamedOpenPolicy named_policy = NamedOpenPolicy::CreateOrResume;
    bool strict_start_match = false;  // If true & checkpoint exists with different start position => ConfigMismatch
    WaitStrategyConfig wait_strategy{};

    [[nodiscard]] static SubscribeOptions Anonymous(StartPosition start = StartPosition::Earliest()) {
        SubscribeOptions opt;
        opt.name = std::nullopt;
        opt.start_position = start;
        return opt;
    }

    [[nodiscard]] static SubscribeOptions Named(std::string sub_name,
                                                StartPosition start = StartPosition::Earliest(),
                                                NamedOpenPolicy policy = NamedOpenPolicy::CreateOrResume,
                                                bool strict_match = false) {
        SubscribeOptions opt;
        opt.name = std::move(sub_name);
        opt.start_position = start;
        opt.named_policy = policy;
        opt.strict_start_match = strict_match;
        return opt;
    }
};

}  // namespace chroniclepulse
