#include "storage/file_mapping.hpp"
#include "chroniclepulse/version.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>

namespace chroniclepulse::detail {

FileMapping::FileMapping(FileMapping&& other) noexcept
    : fd_(std::move(other.fd_)),
      data_(other.data_),
      size_(other.size_),
      writable_(other.writable_) {
    other.data_ = nullptr;
    other.size_ = 0;
    other.writable_ = false;
}

FileMapping& FileMapping::operator=(FileMapping&& other) noexcept {
    if (this != &other) {
        reset();
        fd_ = std::move(other.fd_);
        data_ = other.data_;
        size_ = other.size_;
        writable_ = other.writable_;
        other.data_ = nullptr;
        other.size_ = 0;
        other.writable_ = false;
    }
    return *this;
}

FileMapping::~FileMapping() {
    reset();
}

void FileMapping::reset() noexcept {
    if (data_ != nullptr) {
        ::munmap(data_, static_cast<size_t>(size_));
        data_ = nullptr;
    }
    size_ = 0;
    writable_ = false;
    fd_.reset();
}

Result<FileMapping> FileMapping::map_fd(UniqueFd fd, uint64_t size, bool writable) {
    if (!fd.valid() || size == 0) {
        return Status::Error(ErrorCode::InvalidArgument, "invalid fd or zero mapping size");
    }
    int prot = writable ? (PROT_READ | PROT_WRITE) : PROT_READ;
    void* ptr = ::mmap(nullptr, static_cast<size_t>(size), prot, MAP_SHARED, fd.get(), 0);
    if (ptr == MAP_FAILED) {
        int err = errno;
        return Status::Error(errno_to_error_code(err), "mmap(MAP_SHARED) failed", err);
    }
    FileMapping m;
    m.fd_ = std::move(fd);
    m.data_ = static_cast<uint8_t*>(ptr);
    m.size_ = size;
    m.writable_ = writable;
    return m;
}

Result<FileMapping> FileMapping::open_existing(const std::filesystem::path& path,
                                               uint64_t expected_min_size,
                                               bool writable) {
    int flags = writable ? O_RDWR : O_RDONLY;
    auto fd_res = open_cloexec(path, flags);
    if (!fd_res) {
        return fd_res.status();
    }
    auto sz_res = file_size_fd(fd_res.value().get());
    if (!sz_res) {
        return sz_res.status();
    }
    if (sz_res.value() < expected_min_size) {
        return Status::Error(ErrorCode::CorruptedData,
                             "file smaller than expected size: " + path.string());
    }
    return map_fd(std::move(fd_res.value()), sz_res.value(), writable);
}

Status FileMapping::sync_all() const {
    if (!fd_.valid()) {
        return Status::Error(ErrorCode::InvalidArgument, "mapping not open");
    }
    return fsync_fd(fd_.get());
}

Status FileMapping::sync_data() const {
    if (!fd_.valid()) {
        return Status::Error(ErrorCode::InvalidArgument, "mapping not open");
    }
    return fdatasync_fd(fd_.get());
}

void FileMapping::prefault_zero_pages(uint64_t start_offset) noexcept {
    if (!writable_ || data_ == nullptr || start_offset >= size_) {
        return;
    }
    // Touch one 8-byte word per 4 KiB page (write 0) to materialize page table entries and
    // eliminate minor page faults during hot-path appends.
    uint64_t off = (start_offset + kPageSize - 1) & ~(uint64_t{kPageSize} - 1);
    if (start_offset % kPageSize == 0) {
        off = start_offset;
    }
    volatile uint64_t* base = reinterpret_cast<volatile uint64_t*>(data_);
    for (uint64_t pos = off; pos + sizeof(uint64_t) <= size_; pos += kPageSize) {
        base[pos / sizeof(uint64_t)] = 0ULL;
    }
}

void FileMapping::advise_sequential() noexcept {
    if (data_ != nullptr && size_ > 0) {
        ::madvise(data_, static_cast<size_t>(size_), MADV_SEQUENTIAL);
    }
}

}  // namespace chroniclepulse::detail
