#pragma once

#include <cstdint>

namespace chroniclepulse {

struct MetricsSnapshot {
    uint64_t append_calls = 0;
    uint64_t append_success = 0;
    uint64_t append_bytes = 0;
    uint64_t append_errors = 0;
    uint64_t reserve_aborts = 0;
    uint64_t poll_hits = 0;
    uint64_t poll_empty = 0;
    uint64_t poll_bytes = 0;
    uint64_t segment_rolls = 0;
    uint64_t preheat_hits = 0;
    uint64_t preheat_misses = 0;
    uint64_t lock_recoveries = 0;
    uint64_t index_hits = 0;
    uint64_t index_fallbacks = 0;
    uint64_t checkpoint_saves = 0;
};

}  // namespace chroniclepulse
