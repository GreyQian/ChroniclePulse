#pragma once

#include "chroniclepulse/types.hpp"

#include <cstdint>
#include <filesystem>
#include <string_view>

namespace chroniclepulse::detail {

struct LoadedCheckpoint {
    Sequence next_sequence = 0;
    uint64_t generation = 0;
    uint64_t saved_time_ns = 0;
};

class CheckpointStore {
public:
    // Remove stray <name>.ckpt.tmp.* files (call only while holding <name>.lock exclusively).
    static void cleanup_temp_files(const std::filesystem::path& subscriptions_dir,
                                   std::string_view name) noexcept;

    [[nodiscard]] static Result<LoadedCheckpoint> load(
        const std::filesystem::path& subscriptions_dir,
        std::string_view name,
        const QueueId& expected_queue_id);

    [[nodiscard]] static Status save(
        const std::filesystem::path& subscriptions_dir,
        std::string_view name,
        const QueueId& queue_id,
        Sequence next_sequence,
        uint64_t new_generation);
};

}  // namespace chroniclepulse::detail
