#pragma once

#include "chroniclepulse/types.hpp"
#include "storage/filesystem.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>

namespace chroniclepulse::detail {

class FileMapping {
public:
    FileMapping() noexcept = default;
    FileMapping(FileMapping&& other) noexcept;
    FileMapping& operator=(FileMapping&& other) noexcept;
    FileMapping(const FileMapping&) = delete;
    FileMapping& operator=(const FileMapping&) = delete;
    ~FileMapping();

    [[nodiscard]] static Result<FileMapping> map_fd(UniqueFd fd,
                                                    uint64_t size,
                                                    bool writable);
    [[nodiscard]] static Result<FileMapping> open_existing(const std::filesystem::path& path,
                                                           uint64_t expected_min_size,
                                                           bool writable);

    void reset() noexcept;
    [[nodiscard]] bool valid() const noexcept { return data_ != nullptr; }
    [[nodiscard]] uint8_t* mutable_data() noexcept { return writable_ ? data_ : nullptr; }
    [[nodiscard]] const uint8_t* data() const noexcept { return data_; }
    [[nodiscard]] uint64_t size() const noexcept { return size_; }
    [[nodiscard]] bool writable() const noexcept { return writable_; }
    [[nodiscard]] int fd() const noexcept { return fd_.get(); }

    [[nodiscard]] Status sync_all() const;
    [[nodiscard]] Status sync_data() const;
    void prefault_zero_pages(uint64_t start_offset, uint64_t max_bytes = 0) noexcept;
    void advise_sequential() noexcept;
    void advise_willneed() const noexcept;

private:
    UniqueFd fd_;
    uint8_t* data_ = nullptr;
    uint64_t size_ = 0;
    bool writable_ = false;
};

}  // namespace chroniclepulse::detail
