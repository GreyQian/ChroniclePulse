#include "chroniclepulse/types.hpp"

#include <cstdio>
#include <cstring>

namespace chroniclepulse {

std::string QueueId::to_hex() const {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(32);
    for (uint8_t b : bytes) {
        out.push_back(kHex[(b >> 4) & 0x0FU]);
        out.push_back(kHex[b & 0x0FU]);
    }
    return out;
}

std::string_view error_code_name(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::Ok: return "Ok";
        case ErrorCode::NoData: return "NoData";
        case ErrorCode::NotFound: return "NotFound";
        case ErrorCode::AlreadyExists: return "AlreadyExists";
        case ErrorCode::PermissionDenied: return "PermissionDenied";
        case ErrorCode::InvalidArgument: return "InvalidArgument";
        case ErrorCode::ConfigMismatch: return "ConfigMismatch";
        case ErrorCode::UnsupportedFormatVersion: return "UnsupportedFormatVersion";
        case ErrorCode::UnsupportedPlatform: return "UnsupportedPlatform";
        case ErrorCode::MessageTooLarge: return "MessageTooLarge";
        case ErrorCode::InvalidLength: return "InvalidLength";
        case ErrorCode::NoSpace: return "NoSpace";
        case ErrorCode::IoError: return "IoError";
        case ErrorCode::CorruptedData: return "CorruptedData";
        case ErrorCode::CorruptedIndex: return "CorruptedIndex";
        case ErrorCode::CorruptedCheckpoint: return "CorruptedCheckpoint";
        case ErrorCode::MissingSegment: return "MissingSegment";
        case ErrorCode::QueueIdMismatch: return "QueueIdMismatch";
        case ErrorCode::OutOfRange: return "OutOfRange";
        case ErrorCode::ActiveView: return "ActiveView";
        case ErrorCode::ActiveReservation: return "ActiveReservation";
        case ErrorCode::SubscriptionBusy: return "SubscriptionBusy";
        case ErrorCode::SequenceExhausted: return "SequenceExhausted";
        case ErrorCode::Unsupported: return "Unsupported";
        case ErrorCode::LockUnrecoverable: return "LockUnrecoverable";
        case ErrorCode::OutcomeUnknown: return "OutcomeUnknown";
    }
    return "UnknownErrorCode";
}

std::string Status::to_string() const {
    if (ok()) {
        return "Ok";
    }
    std::string out(error_code_name(code));
    if (certainty == OutcomeCertainty::Unknown) {
        out += " [outcome=unknown]";
    }
    if (!message.empty()) {
        out += ": ";
        out += message;
    }
    if (sys_errno != 0) {
        out += " (errno=";
        out += std::to_string(sys_errno);
        out += ": ";
        out += std::strerror(sys_errno);
        out += ")";
    }
    return out;
}

}  // namespace chroniclepulse
