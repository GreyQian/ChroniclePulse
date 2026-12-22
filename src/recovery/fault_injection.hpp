#pragma once

#include "chroniclepulse/types.hpp"

#include <functional>

namespace chroniclepulse::fault {

enum class FaultPoint : uint32_t {
    WriteStart = 0,
    WriteHalfPayload = 1,
    WriteBeforeCommit = 2,
    WriteAfterCommitBeforeHint = 3,
    WriteAfterHintBeforeReturn = 4,
    RollAfterCandidateCreated = 5,
    RollAfterRenameBeforeSeal = 6,
    RollAfterSealBeforeHint = 7,
    RollAfterFirstRecordInNewSeg = 8,
    RecoveryMidRepair = 9,
    CkptPartialWrite = 10,
    CkptBeforeRename = 11,
    CkptAfterRenameBeforeDirSync = 12,
    StoragePreallocFailNoSpace = 13,
    Count = 14,
};

using FaultCallback = std::function<Status()>;

#if CHRONICLEPULSE_ENABLE_FAULT_INJECTION

void set_fault_handler(FaultPoint point, FaultCallback cb);
void clear_fault_handler(FaultPoint point);
void clear_all_fault_handlers();
[[nodiscard]] Status trigger_fault_point(FaultPoint point);

#define CP_FAULT_POINT(point)                                                    \
    do {                                                                         \
        auto cp_fp_status_ = ::chroniclepulse::fault::trigger_fault_point(       \
            ::chroniclepulse::fault::FaultPoint::point);                         \
        if (!cp_fp_status_.ok()) {                                               \
            return cp_fp_status_;                                                \
        }                                                                        \
    } while (false)

#define CP_FAULT_POINT_VOID(point)                                               \
    do {                                                                         \
        (void)::chroniclepulse::fault::trigger_fault_point(                      \
            ::chroniclepulse::fault::FaultPoint::point);                         \
    } while (false)

#else

inline void set_fault_handler(FaultPoint, FaultCallback) {}
inline void clear_fault_handler(FaultPoint) {}
inline void clear_all_fault_handlers() {}
[[nodiscard]] inline Status trigger_fault_point(FaultPoint) { return Status::Ok(); }

#define CP_FAULT_POINT(point) ((void)0)
#define CP_FAULT_POINT_VOID(point) ((void)0)

#endif

}  // namespace chroniclepulse::fault
