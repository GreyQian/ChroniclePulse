#pragma once

#include "chroniclepulse/chroniclepulse.hpp"
#include "core/record_format.hpp"
#include "framework/test_framework.hpp"
#include "storage/crc32c.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace chroniclepulse {

inline std::ostream& operator<<(std::ostream& os, ErrorCode code) {
    return os << error_code_name(code);
}

}  // namespace chroniclepulse

namespace chroniclepulse::test::deep {

inline std::atomic<uint64_t>& total_assertions() noexcept {
    static std::atomic<uint64_t> count{0};
    return count;
}

inline thread_local std::vector<std::string> t_trace_stack;

class ScopedTrace {
public:
    explicit ScopedTrace(std::string msg) { t_trace_stack.push_back(std::move(msg)); }
    ~ScopedTrace() {
        if (!t_trace_stack.empty()) {
            t_trace_stack.pop_back();
        }
    }
    ScopedTrace(const ScopedTrace&) = delete;
    ScopedTrace& operator=(const ScopedTrace&) = delete;
};

[[nodiscard]] inline std::string format_trace_context() {
    if (t_trace_stack.empty()) {
        return {};
    }
    std::ostringstream oss;
    oss << "\n    [Trace Context (seed=" << global_seed() << ")]:";
    for (const auto& s : t_trace_stack) {
        oss << "\n      -> " << s;
    }
    return oss.str();
}

[[nodiscard]] inline size_t count_process_fds() {
    size_t n = 0;
    std::error_code ec;
    for (const auto& _ : std::filesystem::directory_iterator("/proc/self/fd", ec)) {
        (void)_;
        ++n;
    }
    return n;
}

[[nodiscard]] inline size_t count_process_vmas() {
    std::ifstream ifs("/proc/self/maps");
    size_t n = 0;
    std::string line;
    while (std::getline(ifs, line)) {
        ++n;
    }
    return n;
}

// Count active mmap VMAs belonging to ChroniclePulse queue files (.cpq, .idx, control.shm).
// Immune to sanitizer (TSan/ASan) shadow-memory arena allocations while asserting EXACT ZERO
// leaked queue mappings!
[[nodiscard]] inline size_t count_queue_vmas() {
    std::ifstream ifs("/proc/self/maps");
    size_t n = 0;
    std::string line;
    while (std::getline(ifs, line)) {
        if (line.find(".cpq") != std::string::npos ||
            line.find(".idx") != std::string::npos ||
            line.find("control.shm") != std::string::npos) {
            ++n;
        }
    }
    return n;
}

struct DiskAuditReport {
    bool ok = true;
    QueueId queue_id{};
    uint64_t segment_size = 0;
    uint64_t max_message_size = 0;
    uint32_t index_spacing = 0;
    ChecksumMode checksum_mode = ChecksumMode::Crc32c;
    uint64_t authoritative_segments = 0;
    uint64_t total_records = 0;
    uint64_t total_payload_bytes = 0;
    uint64_t verified_index_anchors = 0;
    uint64_t verified_checkpoints = 0;
    std::string error_detail;
};

// Independent raw-byte software oracle:
// Reads `queue.meta`, `segments/seg_*.cpq`, `indexes/seg_*.idx`, and `subscriptions/*.ckpt`
// directly via POSIX `open`/`pread` and `crc32c_software` (bypassing Queue/Tailer/hardware CRC!)
// to prove 100% on-disk binary format compliance with docs/spec-v1.md!
[[nodiscard]] inline DiskAuditReport audit_queue_directory_on_disk(
    const std::filesystem::path& queue_dir,
    bool require_clean_tmp_files = true,
    bool verify_indexes_strict = false) {
    DiskAuditReport rep;
    auto fail = [&](std::string msg) -> DiskAuditReport {
        rep.ok = false;
        rep.error_detail = std::move(msg);
        return rep;
    };

    auto pread_exact = [](int fd, void* dst, size_t len, uint64_t off) -> bool {
        auto* p = static_cast<uint8_t*>(dst);
        size_t rem = len;
        while (rem > 0) {
            ssize_t r = ::pread(fd, p, rem, static_cast<off_t>(off));
            if (r <= 0) {
                if (r < 0 && errno == EINTR) continue;
                return false;
            }
            p += static_cast<size_t>(r);
            off += static_cast<uint64_t>(r);
            rem -= static_cast<size_t>(r);
        }
        return true;
    };

    // 1. Validate queue.meta (4096 bytes) using pure software CRC32C
    const auto meta_path = queue_dir / "queue.meta";
    int mfd = ::open(meta_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (mfd < 0) {
        return fail("failed to open queue.meta");
    }
    struct stat mst{};
    if (::fstat(mfd, &mst) != 0 || mst.st_size != sizeof(detail::QueueMetaFile)) {
        ::close(mfd);
        return fail("queue.meta size != 4096");
    }
    detail::QueueMetaFile meta{};
    if (!pread_exact(mfd, &meta, sizeof(meta), 0)) {
        ::close(mfd);
        return fail("failed to pread queue.meta");
    }
    ::close(mfd);

    if (std::memcmp(meta.magic, detail::kQueueMetaMagic, 8) != 0) {
        return fail("queue.meta magic mismatch");
    }
    if (meta.format_version != kFormatVersion || meta.endian_marker != 0x01020304U ||
        meta.header_size != 4096U || meta.record_alignment != 8U) {
        return fail("queue.meta version/endian/header_size/alignment invalid");
    }
    for (uint8_t b : meta.reserved) {
        if (b != 0U) {
            return fail("queue.meta reserved region contains non-zero byte");
        }
    }
    const uint32_t sw_meta_crc =
        detail::crc32c_software(&meta, offsetof(detail::QueueMetaFile, header_crc32c));
    if (sw_meta_crc != meta.header_crc32c) {
        return fail("queue.meta software CRC32C mismatch");
    }
    if (!detail::validate_queue_geometry(meta.segment_size, meta.max_message_size, meta.index_spacing)) {
        return fail("queue.meta geometry violates segment capacity invariant");
    }

    std::memcpy(rep.queue_id.bytes.data(), meta.queue_id, 16);
    rep.segment_size = meta.segment_size;
    rep.max_message_size = meta.max_message_size;
    rep.index_spacing = meta.index_spacing;
    rep.checksum_mode = (meta.checksum_type == 1U) ? ChecksumMode::Crc32c : ChecksumMode::None;

    if (require_clean_tmp_files) {
        std::error_code ec;
        for (const char* sub : {"segments", "indexes", "subscriptions"}) {
            auto sdir = queue_dir / sub;
            if (!std::filesystem::exists(sdir, ec)) continue;
            for (const auto& entry : std::filesystem::directory_iterator(sdir, ec)) {
                const std::string fn = entry.path().filename().string();
                if (fn.find(".tmp") != std::string::npos) {
                    return fail("leftover temporary file found: " + entry.path().string());
                }
            }
        }
    }

    // 2. Walk authoritative segment chain starting from seg_0000000000.cpq along kStateSealed
    SegmentId seg_id = 0;
    Sequence expected_seq = 0;
    std::vector<uint8_t> seg_buf;

    while (true) {
        char sname[32];
        std::snprintf(sname, sizeof(sname), "seg_%010llu.cpq",
                      static_cast<unsigned long long>(seg_id));
        auto spath = queue_dir / "segments" / sname;
        int sfd = ::open(spath.c_str(), O_RDONLY | O_CLOEXEC);
        if (sfd < 0) {
            return fail("missing authoritative segment: " + spath.string());
        }
        struct stat sst{};
        if (::fstat(sfd, &sst) != 0 || static_cast<uint64_t>(sst.st_size) != meta.segment_size) {
            ::close(sfd);
            return fail("segment size mismatch on " + spath.string());
        }
        seg_buf.resize(static_cast<size_t>(meta.segment_size));
        if (!pread_exact(sfd, seg_buf.data(), seg_buf.size(), 0)) {
            ::close(sfd);
            return fail("failed to read segment " + spath.string());
        }
        ::close(sfd);

        detail::SegmentHeader shdr{};
        std::memcpy(&shdr, seg_buf.data(), sizeof(shdr));
        if (std::memcmp(shdr.magic, detail::kSegmentMagic, 8) != 0 ||
            shdr.format_version != kFormatVersion ||
            shdr.header_size != 4096U ||
            std::memcmp(shdr.queue_id, meta.queue_id, 16) != 0 ||
            shdr.segment_id != seg_id ||
            shdr.base_sequence != expected_seq ||
            shdr.segment_capacity != meta.segment_size ||
            shdr.flags != 0U) {
            return fail("segment header metadata mismatch in " + spath.string());
        }
        const uint32_t sw_shdr_crc =
            detail::crc32c_software(&shdr, offsetof(detail::SegmentHeader, header_crc32c));
        if (sw_shdr_crc != shdr.header_crc32c) {
            return fail("segment header software CRC32C mismatch in " + spath.string());
        }
        for (uint8_t b : shdr.reserved) {
            if (b != 0U) {
                return fail("segment header reserved bytes non-zero in " + spath.string());
            }
        }

        ++rep.authoritative_segments;

        // Track committed record offsets in this segment to cross-check sparse index!
        std::vector<std::pair<Sequence, uint64_t>> seg_records;
        uint64_t off = kSegmentHeaderSize;
        bool sealed_to_next = false;
        Sequence sealed_next_base = 0;

        while (true) {
            if (off < kSegmentHeaderSize || (off % 8ULL) != 0ULL ||
                off + sizeof(detail::RecordHeader) > meta.segment_size) {
                return fail("record offset out of bounds at seg " + std::to_string(seg_id) +
                            " off=" + std::to_string(off));
            }
            detail::RecordHeader rhdr{};
            std::memcpy(&rhdr, seg_buf.data() + off, sizeof(rhdr));
            const uint8_t raw_state = detail::decode_state_raw(rhdr.state_word);
            if (!detail::is_valid_state_raw(raw_state)) {
                return fail("illegal state nibble " + std::to_string(raw_state) +
                            " at seg=" + std::to_string(seg_id) + " off=" + std::to_string(off));
            }
            const auto st = static_cast<detail::RecordState>(raw_state);
            if (st == detail::RecordState::Empty || st == detail::RecordState::Writing) {
                // End of authoritative log!
                break;
            }

            // Independently compute 28-byte record header software CRC32C
            uint8_t hbuf[28];
            std::memcpy(hbuf + 0, &rhdr.state_word, 8);
            std::memcpy(hbuf + 8, &rhdr.sequence, 8);
            std::memcpy(hbuf + 16, &rhdr.payload_crc32c, 4);
            std::memcpy(hbuf + 20, &rhdr.aux, 8);
            const uint32_t sw_rhdr_crc = detail::crc32c_software(hbuf, sizeof(hbuf));
            if (sw_rhdr_crc != rhdr.header_crc32c) {
                return fail("record header software CRC32C mismatch at seq=" +
                            std::to_string(expected_seq));
            }

            if (st == detail::RecordState::Sealed) {
                if (detail::decode_flags(rhdr.state_word) != 0U ||
                    detail::decode_payload_length(rhdr.state_word) != 0ULL ||
                    rhdr.payload_crc32c != 0U ||
                    rhdr.aux != seg_id + 1ULL ||
                    rhdr.sequence != expected_seq) {
                    return fail("corrupted Sealed record at end of seg=" + std::to_string(seg_id));
                }
                sealed_to_next = true;
                sealed_next_base = rhdr.sequence;
                break;
            }

            // Committed record checks
            const uint8_t flags = detail::decode_flags(rhdr.state_word);
            if ((flags & ~detail::kRecordFlagHasCrc32c) != 0U) {
                return fail("reserved record flags set at seq=" + std::to_string(expected_seq));
            }
            const uint64_t plen = detail::decode_payload_length(rhdr.state_word);
            if (plen > meta.max_message_size || rhdr.sequence != expected_seq || rhdr.aux != 0ULL) {
                return fail("invalid Committed record metadata at seq=" + std::to_string(expected_seq));
            }
            uint64_t padded = 0;
            uint64_t total_sz = 0;
            if (!detail::record_total_size_checked(plen, padded, total_sz) ||
                off + total_sz + kSealReserveSize > meta.segment_size) {
                return fail("record overflows seal reserve at seq=" + std::to_string(expected_seq));
            }

            const uint8_t* payload_ptr = seg_buf.data() + off + kRecordHeaderSize;
            if ((flags & detail::kRecordFlagHasCrc32c) != 0U) {
                const uint32_t sw_pcrc =
                    detail::crc32c_software(payload_ptr, static_cast<size_t>(plen));
                if (sw_pcrc != rhdr.payload_crc32c) {
                    return fail("payload software CRC32C mismatch at seq=" +
                                std::to_string(expected_seq));
                }
            } else if (rhdr.payload_crc32c != 0U) {
                return fail("non-zero payload_crc32c when CRC flag disabled at seq=" +
                            std::to_string(expected_seq));
            }

            // Verify trailing padding bytes [plen, padded) are strictly 0x00!
            for (uint64_t p = plen; p < padded; ++p) {
                if (payload_ptr[p] != 0U) {
                    return fail("non-zero trailing padding byte at seq=" +
                                std::to_string(expected_seq));
                }
            }

            seg_records.emplace_back(expected_seq, off);
            ++rep.total_records;
            rep.total_payload_bytes += plen;
            off += total_sz;
            ++expected_seq;
        }

        // Cross-check sparse index file if present
        char iname[32];
        std::snprintf(iname, sizeof(iname), "seg_%010llu.idx",
                      static_cast<unsigned long long>(seg_id));
        auto ipath = queue_dir / "indexes" / iname;
        std::error_code ec;
        if (std::filesystem::exists(ipath, ec)) {
            int ifd = ::open(ipath.c_str(), O_RDONLY | O_CLOEXEC);
            if (ifd >= 0) {
                struct stat ist{};
                if (::fstat(ifd, &ist) == 0 &&
                    static_cast<size_t>(ist.st_size) >= sizeof(detail::SparseIndexHeader)) {
                    std::vector<uint8_t> ibuf(static_cast<size_t>(ist.st_size));
                    if (pread_exact(ifd, ibuf.data(), ibuf.size(), 0)) {
                        detail::SparseIndexHeader ihdr{};
                        std::memcpy(&ihdr, ibuf.data(), sizeof(ihdr));
                        const uint32_t sw_icrc = detail::crc32c_software(
                            &ihdr, offsetof(detail::SparseIndexHeader, header_crc32c));
                        if (verify_indexes_strict &&
                            (std::memcmp(ihdr.magic, detail::kIndexMagic, 8) != 0 ||
                             sw_icrc != ihdr.header_crc32c ||
                             ihdr.segment_id != seg_id ||
                             ihdr.base_sequence != shdr.base_sequence)) {
                            ::close(ifd);
                            return fail("sparse index header invalid on " + ipath.string());
                        }
                        if (sw_icrc == ihdr.header_crc32c) {
                            const size_t n_entries =
                                (ibuf.size() - sizeof(detail::SparseIndexHeader)) /
                                sizeof(detail::SparseIndexEntry);
                            const auto* entries = reinterpret_cast<const detail::SparseIndexEntry*>(
                                ibuf.data() + sizeof(detail::SparseIndexHeader));
                            for (const auto& [rseq, roff] : seg_records) {
                                const uint64_t rel = rseq - shdr.base_sequence;
                                if ((rel % meta.index_spacing) == 0ULL) {
                                    const size_t slot = static_cast<size_t>(rel / meta.index_spacing);
                                    if (slot < n_entries && entries[slot].offset != 0ULL) {
                                        if (entries[slot].expected_seq != rseq ||
                                            entries[slot].offset != roff) {
                                            ::close(ifd);
                                            return fail("sparse index anchor mismatch at seq=" +
                                                        std::to_string(rseq));
                                        }
                                        ++rep.verified_index_anchors;
                                    } else if (verify_indexes_strict) {
                                        ::close(ifd);
                                        return fail("missing expected sparse index anchor at seq=" +
                                                    std::to_string(rseq));
                                    }
                                }
                            }
                        }
                    }
                }
                ::close(ifd);
            }
        } else if (verify_indexes_strict) {
            return fail("missing expected index file " + ipath.string());
        }

        if (!sealed_to_next) {
            break;
        }
        expected_seq = sealed_next_base;
        seg_id += 1;
    }

    // 3. Validate all durable named checkpoints in subscriptions/
    std::error_code ec;
    auto subs_dir = queue_dir / "subscriptions";
    if (std::filesystem::exists(subs_dir, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(subs_dir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            const std::string fn = entry.path().filename().string();
            if (fn.size() > 5 && fn.compare(fn.size() - 5, 5, ".ckpt") == 0) {
                int cfd = ::open(entry.path().c_str(), O_RDONLY | O_CLOEXEC);
                if (cfd < 0) return fail("cannot open checkpoint " + fn);
                struct stat cst{};
                if (::fstat(cfd, &cst) != 0 || cst.st_size != sizeof(detail::CheckpointFile)) {
                    ::close(cfd);
                    return fail("invalid checkpoint size on " + fn);
                }
                detail::CheckpointFile ck{};
                if (!pread_exact(cfd, &ck, sizeof(ck), 0)) {
                    ::close(cfd);
                    return fail("failed to read checkpoint " + fn);
                }
                ::close(cfd);
                const uint32_t sw_ccrc =
                    detail::crc32c_software(&ck, offsetof(detail::CheckpointFile, crc32c));
                if (std::memcmp(ck.magic, detail::kCheckpointMagic, 8) != 0 ||
                    ck.format_version != kFormatVersion ||
                    std::memcmp(ck.queue_id, meta.queue_id, 16) != 0 ||
                    sw_ccrc != ck.crc32c ||
                    ck.next_sequence > rep.total_records) {
                    return fail("invalid checkpoint contents in " + fn);
                }
                ++rep.verified_checkpoints;
            }
        }
    }

    return rep;
}

}  // namespace chroniclepulse::test::deep

#define CP_SCOPED_TRACE(msg_expr)                                                      \
    std::ostringstream CP_CONCAT(cp_trace_oss_, __LINE__);                             \
    CP_CONCAT(cp_trace_oss_, __LINE__) << msg_expr;                                    \
    ::chroniclepulse::test::deep::ScopedTrace CP_CONCAT(cp_trace_guard_, __LINE__)(    \
        CP_CONCAT(cp_trace_oss_, __LINE__).str())

#define CP_VERIFY(cond)                                                                \
    do {                                                                               \
        ::chroniclepulse::test::deep::total_assertions().fetch_add(                    \
            1, std::memory_order_relaxed);                                             \
        if (!(cond)) {                                                                 \
            std::ostringstream cp_voss_;                                               \
            cp_voss_ << __FILE__ << ":" << __LINE__ << ": verification failed: "       \
                     << #cond << ::chroniclepulse::test::deep::format_trace_context(); \
            throw ::chroniclepulse::test::TestFailure(cp_voss_.str());                 \
        }                                                                              \
    } while (false)

#define CP_VERIFY_EQ(lhs, rhs)                                                         \
    do {                                                                               \
        ::chroniclepulse::test::deep::total_assertions().fetch_add(                    \
            1, std::memory_order_relaxed);                                             \
        auto cp_vl_ = (lhs);                                                           \
        auto cp_vr_ = (rhs);                                                           \
        if (!(cp_vl_ == cp_vr_)) {                                                     \
            std::ostringstream cp_voss_;                                               \
            cp_voss_ << __FILE__ << ":" << __LINE__ << ": expected " << #lhs           \
                     << " == " << #rhs << " (got " << cp_vl_ << " vs " << cp_vr_       \
                     << ")" << ::chroniclepulse::test::deep::format_trace_context();   \
            throw ::chroniclepulse::test::TestFailure(cp_voss_.str());                 \
        }                                                                              \
    } while (false)

#define CP_VERIFY_OK(res)                                                              \
    do {                                                                               \
        ::chroniclepulse::test::deep::total_assertions().fetch_add(                    \
            1, std::memory_order_relaxed);                                             \
        const auto& cp_vres_ = (res);                                                  \
        if (!cp_vres_.ok()) {                                                          \
            std::ostringstream cp_voss_;                                               \
            cp_voss_ << __FILE__ << ":" << __LINE__ << ": expected Ok for " << #res    \
                     << ", got " << cp_vres_.status().to_string()                      \
                     << ::chroniclepulse::test::deep::format_trace_context();          \
            throw ::chroniclepulse::test::TestFailure(cp_voss_.str());                 \
        }                                                                              \
    } while (false)

#define CP_VERIFY_ERR(res, expected_code)                                              \
    do {                                                                               \
        ::chroniclepulse::test::deep::total_assertions().fetch_add(                    \
            1, std::memory_order_relaxed);                                             \
        const auto& cp_vres_ = (res);                                                  \
        if (cp_vres_.ok() || cp_vres_.error_code() != (expected_code)) {               \
            std::ostringstream cp_voss_;                                               \
            cp_voss_ << __FILE__ << ":" << __LINE__ << ": expected error "             \
                     << ::chroniclepulse::error_code_name(expected_code)               \
                     << " for " << #res << ", got "                                    \
                     << (cp_vres_.ok() ? std::string("Ok")                             \
                                       : cp_vres_.status().to_string())                \
                     << ::chroniclepulse::test::deep::format_trace_context();          \
            throw ::chroniclepulse::test::TestFailure(cp_voss_.str());                 \
        }                                                                              \
    } while (false)

#define CP_DEEP_TEST_MAIN()                                                            \
    int main(int argc, char** argv) {                                                  \
        int rc = ::chroniclepulse::test::run_all_tests(argc, argv);                    \
        std::cout << "[ VERIFY   ] total_assertions_checked="                          \
                  << ::chroniclepulse::test::deep::total_assertions().load() << "\n";  \
        return rc;                                                                     \
    }
