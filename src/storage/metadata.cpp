#include "storage/metadata.hpp"
#include "storage/filesystem.hpp"

#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace chroniclepulse::detail {

Result<LoadedQueueMeta> load_queue_meta(const std::filesystem::path& meta_path,
                                        const QueueConfig& requested) {
    auto fd_res = open_cloexec(meta_path, O_RDONLY);
    if (!fd_res) {
        return fd_res.status();
    }

    auto sz_res = file_size_fd(fd_res.value().get());
    if (!sz_res) {
        return sz_res.status();
    }
    if (sz_res.value() != sizeof(QueueMetaFile)) {
        return Status::Error(ErrorCode::CorruptedData,
                             "queue.meta has invalid file size");
    }

    QueueMetaFile meta{};
    auto rd = read_all(fd_res.value().get(), &meta, sizeof(meta));
    if (!rd.ok()) {
        return rd;
    }

    if (std::memcmp(meta.magic, kQueueMetaMagic, sizeof(kQueueMetaMagic)) != 0) {
        return Status::Error(ErrorCode::CorruptedData, "queue.meta magic mismatch");
    }
    if (meta.endian_marker != kEndianMarker) {
        return Status::Error(ErrorCode::UnsupportedPlatform, "queue.meta endianness mismatch");
    }
    if (meta.format_version != kFormatVersion) {
        return Status::Error(ErrorCode::UnsupportedFormatVersion,
                             "unsupported queue.meta format_version=" +
                                 std::to_string(meta.format_version));
    }
    if (meta.header_size != sizeof(QueueMetaFile)) {
        return Status::Error(ErrorCode::CorruptedData, "queue.meta header_size mismatch");
    }
    if (meta.header_crc32c != compute_queue_meta_crc(meta)) {
        return Status::Error(ErrorCode::CorruptedData, "queue.meta CRC32C mismatch");
    }
    if (meta.record_alignment != kRecordAlignment) {
        return Status::Error(ErrorCode::CorruptedData, "queue.meta record_alignment mismatch");
    }
    if (meta.checksum_type > static_cast<uint32_t>(ChecksumMode::Crc32c)) {
        return Status::Error(ErrorCode::CorruptedData, "queue.meta invalid checksum_type");
    }
    if (!validate_queue_geometry(meta.segment_size, meta.max_message_size, meta.index_spacing)) {
        return Status::Error(ErrorCode::CorruptedData, "queue.meta invalid geometry");
    }

    if (requested.verify_config_on_open) {
        if (requested.segment_size != meta.segment_size) {
            return Status::Error(ErrorCode::ConfigMismatch,
                                 "segment_size mismatch with existing queue.meta");
        }
        if (requested.max_message_size != meta.max_message_size) {
            return Status::Error(ErrorCode::ConfigMismatch,
                                 "max_message_size mismatch with existing queue.meta");
        }
        if (requested.index_spacing != meta.index_spacing) {
            return Status::Error(ErrorCode::ConfigMismatch,
                                 "index_spacing mismatch with existing queue.meta");
        }
        if (static_cast<uint32_t>(requested.checksum_mode) != meta.checksum_type) {
            return Status::Error(ErrorCode::ConfigMismatch,
                                 "checksum_mode mismatch with existing queue.meta");
        }
    }

    LoadedQueueMeta out;
    out.raw = meta;
    std::memcpy(out.queue_id.bytes.data(), meta.queue_id, 16);
    if (out.queue_id.is_zero()) {
        return Status::Error(ErrorCode::CorruptedData, "queue.meta has zero queue_id");
    }

    out.effective_config = requested;
    out.effective_config.segment_size = meta.segment_size;
    out.effective_config.max_message_size = meta.max_message_size;
    out.effective_config.index_spacing = meta.index_spacing;
    out.effective_config.checksum_mode = static_cast<ChecksumMode>(meta.checksum_type);
    return out;
}

Result<LoadedQueueMeta> create_queue_meta(const std::filesystem::path& dir,
                                          const QueueConfig& requested) {
    if (!validate_queue_geometry(requested.segment_size, requested.max_message_size,
                                 requested.index_spacing)) {
        return Status::Error(ErrorCode::InvalidArgument,
                             "invalid queue geometry: check segment_size, max_message_size, index_spacing");
    }

    QueueMetaFile meta{};
    std::memcpy(meta.magic, kQueueMetaMagic, sizeof(kQueueMetaMagic));
    meta.format_version = kFormatVersion;
    meta.endian_marker = kEndianMarker;
    meta.header_size = sizeof(QueueMetaFile);
    meta.checksum_type = static_cast<uint32_t>(requested.checksum_mode);
    QueueId qid = generate_queue_id();
    std::memcpy(meta.queue_id, qid.bytes.data(), 16);
    meta.segment_size = requested.segment_size;
    meta.max_message_size = requested.max_message_size;
    meta.record_alignment = static_cast<uint32_t>(kRecordAlignment);
    meta.index_spacing = requested.index_spacing;
    meta.created_time_ns = now_realtime_ns();
    meta.header_crc32c = compute_queue_meta_crc(meta);

    auto tmp_path = dir / ("queue.meta.tmp." + std::to_string(::getpid()) + "." +
                           std::to_string(now_monotonic_ns()));
    auto final_path = dir / "queue.meta";

    {
        auto fd_res = open_cloexec(tmp_path, O_CREAT | O_EXCL | O_WRONLY, 0644);
        if (!fd_res) {
            return fd_res.status();
        }
        auto wr = write_all(fd_res.value().get(), &meta, sizeof(meta));
        if (!wr.ok()) {
            ::unlink(tmp_path.c_str());
            return wr;
        }
        auto sync = fsync_fd(fd_res.value().get());
        if (!sync.ok()) {
            ::unlink(tmp_path.c_str());
            return sync;
        }
    }

    if (::rename(tmp_path.c_str(), final_path.c_str()) != 0) {
        int err = errno;
        ::unlink(tmp_path.c_str());
        return Status::Error(errno_to_error_code(err), "rename queue.meta failed", err);
    }

    auto dir_sync = fsync_dir(dir);
    if (!dir_sync.ok()) {
        return dir_sync;
    }

    LoadedQueueMeta out;
    out.raw = meta;
    out.queue_id = qid;
    out.effective_config = requested;
    return out;
}

}  // namespace chroniclepulse::detail
