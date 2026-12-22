#pragma once

#include "chroniclepulse/config.hpp"
#include "chroniclepulse/types.hpp"
#include "core/record_format.hpp"

#include <filesystem>

namespace chroniclepulse::detail {

struct LoadedQueueMeta {
    QueueMetaFile raw{};
    QueueId queue_id{};
    QueueConfig effective_config{};
};

[[nodiscard]] Result<LoadedQueueMeta> load_queue_meta(const std::filesystem::path& meta_path,
                                                      const QueueConfig& requested);

[[nodiscard]] Result<LoadedQueueMeta> create_queue_meta(const std::filesystem::path& dir,
                                                        const QueueConfig& requested);

}  // namespace chroniclepulse::detail
