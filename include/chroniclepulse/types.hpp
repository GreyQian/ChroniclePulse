#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace chroniclepulse {

static_assert(std::endian::native == std::endian::little,
              "ChroniclePulse requires a little-endian platform");
static_assert(sizeof(void*) == 8,
              "ChroniclePulse requires a 64-bit platform");

using Sequence = uint64_t;
using SegmentId = uint64_t;
using ByteSpan = std::span<const std::byte>;
using MutableByteSpan = std::span<std::byte>;

inline constexpr Sequence kInvalidSequence = std::numeric_limits<Sequence>::max();
inline constexpr SegmentId kInvalidSegmentId = std::numeric_limits<SegmentId>::max();

struct QueueId {
    std::array<uint8_t, 16> bytes{};

    [[nodiscard]] bool operator==(const QueueId& other) const noexcept = default;
    [[nodiscard]] bool is_zero() const noexcept {
        for (uint8_t b : bytes) {
            if (b != 0) {
                return false;
            }
        }
        return true;
    }
    [[nodiscard]] std::string to_hex() const;
};

enum class ErrorCode : uint32_t {
    Ok = 0,
    NoData = 1,
    NotFound = 2,
    AlreadyExists = 3,
    PermissionDenied = 4,
    InvalidArgument = 5,
    ConfigMismatch = 6,
    UnsupportedFormatVersion = 7,
    UnsupportedPlatform = 8,
    MessageTooLarge = 9,
    InvalidLength = 10,
    NoSpace = 11,
    IoError = 12,
    CorruptedData = 13,
    CorruptedIndex = 14,
    CorruptedCheckpoint = 15,
    MissingSegment = 16,
    QueueIdMismatch = 17,
    OutOfRange = 18,
    ActiveView = 19,
    ActiveReservation = 20,
    SubscriptionBusy = 21,
    SequenceExhausted = 22,
    Unsupported = 23,
    LockUnrecoverable = 24,
    OutcomeUnknown = 25,
};

[[nodiscard]] std::string_view error_code_name(ErrorCode code) noexcept;

enum class OutcomeCertainty : uint8_t {
    Certain = 0,
    Unknown = 1,
};

struct Status {
    ErrorCode code = ErrorCode::Ok;
    int sys_errno = 0;
    OutcomeCertainty certainty = OutcomeCertainty::Certain;
    std::string message;

    [[nodiscard]] static Status Ok() noexcept { return Status{}; }

    [[nodiscard]] static Status Error(ErrorCode c,
                                      std::string msg = {},
                                      int err = 0,
                                      OutcomeCertainty cert = OutcomeCertainty::Certain) {
        return Status{c, err, cert, std::move(msg)};
    }

    [[nodiscard]] bool ok() const noexcept { return code == ErrorCode::Ok; }
    [[nodiscard]] bool is_no_data() const noexcept { return code == ErrorCode::NoData; }
    [[nodiscard]] ErrorCode error_code() const noexcept { return code; }
    [[nodiscard]] const Status& status() const noexcept { return *this; }
    [[nodiscard]] explicit operator bool() const noexcept { return ok(); }
    [[nodiscard]] std::string to_string() const;
};

// Lightweight C++20/23 compatible Result<T> (zero external dependencies).
template <typename T>
class Result {
public:
    Result(const T& value) : has_value_(true) { new (&storage_.value) T(value); }
    Result(T&& value) noexcept(std::is_nothrow_move_constructible_v<T>) : has_value_(true) {
        new (&storage_.value) T(std::move(value));
    }
    template <typename... Args>
    explicit Result(std::in_place_t,
                    Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>)
        : has_value_(true) {
        new (&storage_.value) T(std::forward<Args>(args)...);
    }
    Result(Status status) : has_value_(false) {
        new (&storage_.status) Status(std::move(status));
    }

    Result(const Result& other) : has_value_(other.has_value_) {
        if (has_value_) {
            new (&storage_.value) T(other.storage_.value);
        } else {
            new (&storage_.status) Status(other.storage_.status);
        }
    }

    Result(Result&& other) noexcept(std::is_nothrow_move_constructible_v<T>)
        : has_value_(other.has_value_) {
        if (has_value_) {
            new (&storage_.value) T(std::move(other.storage_.value));
        } else {
            new (&storage_.status) Status(std::move(other.storage_.status));
        }
    }

    Result& operator=(const Result& other) {
        if (this == &other) {
            return *this;
        }
        destroy();
        has_value_ = other.has_value_;
        if (has_value_) {
            new (&storage_.value) T(other.storage_.value);
        } else {
            new (&storage_.status) Status(other.storage_.status);
        }
        return *this;
    }

    Result& operator=(Result&& other) noexcept(std::is_nothrow_move_constructible_v<T>) {
        if (this == &other) {
            return *this;
        }
        destroy();
        has_value_ = other.has_value_;
        if (has_value_) {
            new (&storage_.value) T(std::move(other.storage_.value));
        } else {
            new (&storage_.status) Status(std::move(other.storage_.status));
        }
        return *this;
    }

    ~Result() { destroy(); }

    [[nodiscard]] bool ok() const noexcept { return has_value_; }
    [[nodiscard]] explicit operator bool() const noexcept { return has_value_; }

    [[nodiscard]] T& value() & noexcept { return storage_.value; }
    [[nodiscard]] const T& value() const& noexcept { return storage_.value; }
    [[nodiscard]] T&& value() && noexcept { return std::move(storage_.value); }

    [[nodiscard]] const Status& status() const noexcept {
        static const Status kOk = Status::Ok();
        return has_value_ ? kOk : storage_.status;
    }

    [[nodiscard]] ErrorCode error_code() const noexcept {
        return has_value_ ? ErrorCode::Ok : storage_.status.code;
    }

private:
    void destroy() noexcept {
        if (has_value_) {
            storage_.value.~T();
        } else {
            storage_.status.~Status();
        }
    }

    union Storage {
        T value;
        Status status;
        Storage() {}
        ~Storage() {}
    } storage_;
    bool has_value_;
};

}  // namespace chroniclepulse
