#include "recovery/fault_injection.hpp"

#if CHRONICLEPULSE_ENABLE_FAULT_INJECTION
#include <array>
#include <mutex>

namespace chroniclepulse::fault {

namespace {
std::mutex g_fault_mu;
std::array<FaultCallback, static_cast<size_t>(FaultPoint::Count)> g_handlers;
}  // namespace

void set_fault_handler(FaultPoint point, FaultCallback cb) {
    std::lock_guard<std::mutex> lock(g_fault_mu);
    g_handlers[static_cast<size_t>(point)] = std::move(cb);
}

void clear_fault_handler(FaultPoint point) {
    std::lock_guard<std::mutex> lock(g_fault_mu);
    g_handlers[static_cast<size_t>(point)] = nullptr;
}

void clear_all_fault_handlers() {
    std::lock_guard<std::mutex> lock(g_fault_mu);
    for (auto& h : g_handlers) {
        h = nullptr;
    }
}

Status trigger_fault_point(FaultPoint point) {
    FaultCallback cb;
    {
        std::lock_guard<std::mutex> lock(g_fault_mu);
        cb = g_handlers[static_cast<size_t>(point)];
    }
    if (cb) {
        return cb();
    }
    return Status::Ok();
}

}  // namespace chroniclepulse::fault

#endif
