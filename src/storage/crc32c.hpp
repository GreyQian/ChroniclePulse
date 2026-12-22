#pragma once

#include <cstddef>
#include <cstdint>

namespace chroniclepulse::detail {

[[nodiscard]] uint32_t crc32c_software(const void* data, size_t len, uint32_t init = 0) noexcept;
[[nodiscard]] uint32_t crc32c(const void* data, size_t len, uint32_t init = 0) noexcept;
[[nodiscard]] uint32_t crc32c_record_header_slow(uint64_t state_word,
                                                 uint64_t sequence,
                                                 uint32_t payload_crc,
                                                 uint64_t aux) noexcept;
[[nodiscard]] bool crc32c_has_hardware_support() noexcept;
[[nodiscard]] bool crc32c_has_pclmul_support() noexcept;

}  // namespace chroniclepulse::detail
