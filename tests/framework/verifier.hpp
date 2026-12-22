#pragma once

#include "chroniclepulse/types.hpp"
#include "storage/crc32c.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace chroniclepulse::test {

// Deterministic self-verifying test message payload generator.
// For length >= 24, embeds (producer_id, local_seq, seed) + deterministic body bytes.
// For shorter lengths (including 0), deterministic body is verified via external ledger hash.
struct TestMessageSpec {
    uint32_t producer_id = 0;
    uint64_t local_seq = 0;
    uint64_t seed = 0;
    size_t length = 0;
};

inline std::vector<std::byte> generate_test_payload(const TestMessageSpec& spec) {
    std::vector<std::byte> buf(spec.length);
    if (spec.length >= 24) {
        uint64_t pid = spec.producer_id;
        std::memcpy(buf.data() + 0, &pid, 8);
        std::memcpy(buf.data() + 8, &spec.local_seq, 8);
        std::memcpy(buf.data() + 16, &spec.seed, 8);
        uint64_t state = (pid * 0x9E3779B97F4A7C15ULL) ^
                         (spec.local_seq * 0xBF58476D1CE4E5B9ULL) ^ spec.seed;
        for (size_t i = 24; i < spec.length; ++i) {
            state = state * 6364136223846793005ULL + 1442695040888963407ULL;
            buf[i] = static_cast<std::byte>((state >> 56) & 0xFFU);
        }
    } else {
        uint64_t state = (uint64_t{spec.producer_id} * 0x9E3779B97F4A7C15ULL) ^
                         (spec.local_seq * 0xBF58476D1CE4E5B9ULL) ^ spec.seed;
        for (size_t i = 0; i < spec.length; ++i) {
            state = state * 6364136223846793005ULL + 1442695040888963407ULL;
            buf[i] = static_cast<std::byte>((state >> 56) & 0xFFU);
        }
    }
    return buf;
}

struct ProducedLedgerEntry {
    Sequence queue_seq = kInvalidSequence;
    uint32_t producer_id = 0;
    uint64_t local_seq = 0;
    uint32_t length = 0;
    uint32_t payload_crc = 0;
};

struct ConsumedLedgerEntry {
    Sequence queue_seq = kInvalidSequence;
    uint32_t length = 0;
    uint32_t payload_crc = 0;
};

struct VerificationReport {
    bool ok = true;
    size_t total_expected = 0;
    size_t missing = 0;
    size_t extra = 0;
    size_t duplicates = 0;
    size_t out_of_order = 0;
    size_t payload_mismatch = 0;
    std::string first_error;
};

// Verify combined producer ledgers form a unique, contiguous [0..N-1] total order preserving
// per-producer local_seq ordering.
inline VerificationReport verify_producer_global_order(
    std::vector<ProducedLedgerEntry>& all_produced,
    size_t num_producers,
    size_t expected_per_producer) {
    VerificationReport r;
    const size_t expected_total = num_producers * expected_per_producer;
    r.total_expected = expected_total;

    std::sort(all_produced.begin(), all_produced.end(),
              [](const ProducedLedgerEntry& a, const ProducedLedgerEntry& b) {
                  return a.queue_seq < b.queue_seq;
              });

    if (all_produced.size() != expected_total) {
        r.ok = false;
        r.first_error = "produced count mismatch: got " + std::to_string(all_produced.size()) +
                        " expected " + std::to_string(expected_total);
        return r;
    }

    std::vector<uint64_t> next_local(num_producers, 0);
    for (size_t i = 0; i < all_produced.size(); ++i) {
        const auto& e = all_produced[i];
        if (e.queue_seq != i) {
            r.ok = false;
            r.first_error = "non-contiguous or duplicate queue_seq at index " +
                            std::to_string(i) + ": got " + std::to_string(e.queue_seq);
            return r;
        }
        if (e.producer_id >= num_producers) {
            r.ok = false;
            r.first_error = "invalid producer_id=" + std::to_string(e.producer_id);
            return r;
        }
        if (e.local_seq != next_local[e.producer_id]) {
            r.ok = false;
            r.out_of_order++;
            r.first_error = "per-producer order violation for P" +
                            std::to_string(e.producer_id) + ": expected local_seq=" +
                            std::to_string(next_local[e.producer_id]) + " got " +
                            std::to_string(e.local_seq) + " at queue_seq=" +
                            std::to_string(e.queue_seq);
            return r;
        }
        next_local[e.producer_id]++;
    }
    return r;
}

// Verify a single consumer observed the exact expected sequence [start_seq .. start_seq + count - 1]
// with zero missing, extra, duplicate, out-of-order, or payload mismatches.
inline VerificationReport verify_consumer_against_global(
    const std::vector<ProducedLedgerEntry>& sorted_global,
    const std::vector<ConsumedLedgerEntry>& consumed,
    Sequence start_seq = 0) {
    VerificationReport r;
    const size_t expected_count =
        (start_seq <= sorted_global.size()) ? (sorted_global.size() - start_seq) : 0;
    r.total_expected = expected_count;

    if (consumed.size() < expected_count) {
        r.missing = expected_count - consumed.size();
    } else if (consumed.size() > expected_count) {
        r.extra = consumed.size() - expected_count;
    }

    const size_t n = std::min(expected_count, consumed.size());
    for (size_t i = 0; i < n; ++i) {
        const auto& exp = sorted_global[start_seq + i];
        const auto& got = consumed[i];
        if (got.queue_seq != exp.queue_seq) {
            r.ok = false;
            r.out_of_order++;
            if (r.first_error.empty()) {
                r.first_error = "seq mismatch at offset " + std::to_string(i) + ": expected " +
                                std::to_string(exp.queue_seq) + " got " +
                                std::to_string(got.queue_seq);
            }
            break;
        }
        if (got.length != exp.length || got.payload_crc != exp.payload_crc) {
            r.ok = false;
            r.payload_mismatch++;
            if (r.first_error.empty()) {
                r.first_error = "payload mismatch at seq " + std::to_string(exp.queue_seq) +
                                ": len " + std::to_string(got.length) + " vs " +
                                std::to_string(exp.length);
            }
            break;
        }
    }

    if (r.missing != 0 || r.extra != 0 || r.duplicates != 0 ||
        r.out_of_order != 0 || r.payload_mismatch != 0) {
        r.ok = false;
        if (r.first_error.empty()) {
            r.first_error = "count mismatch: expected " + std::to_string(expected_count) +
                            " got " + std::to_string(consumed.size());
        }
    }
    return r;
}

}  // namespace chroniclepulse::test
