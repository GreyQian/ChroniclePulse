#include "chroniclepulse/platform.hpp"

#include <filesystem>
#include <iostream>

int main(int argc, char** argv) {
    std::filesystem::path dir = (argc > 1) ? std::filesystem::path(argv[1])
                                           : std::filesystem::temp_directory_path();
    auto res = chroniclepulse::probe_platform(dir, true);
    if (!res) {
        std::cerr << "Platform probe failed: " << res.status().to_string() << "\n";
        return 1;
    }
    const auto& p = res.value();
    std::cout << "ChroniclePulse Linux Platform Probe\n"
              << "  directory            : " << dir << "\n"
              << "  overall_supported    : " << (p.supported ? "YES" : "NO") << "\n"
              << "  filesystem           : " << p.filesystem.fs_name
              << " (magic=0x" << std::hex << p.filesystem.fs_magic << std::dec
              << ", supported=" << (p.filesystem.supported ? "yes" : "no") << ")\n"
              << "  page_size            : " << p.page_size << "\n"
              << "  atomic64_lock_free   : " << (p.atomic64_always_lock_free ? "yes" : "no") << "\n"
              << "  mmap_shared          : " << (p.mmap_shared_supported ? "yes" : "no") << "\n"
              << "  fallocate            : " << (p.fallocate_supported ? "yes" : "no") << "\n"
              << "  flock                : " << (p.flock_supported ? "yes" : "no") << "\n"
              << "  pshared_robust_mutex : " << (p.pshared_robust_mutex_supported ? "yes" : "no") << "\n"
              << "  clock_monotonic      : " << (p.monotonic_clock_supported ? "yes" : "no") << "\n"
              << "  sse42_crc32c_hw      : " << (p.sse42_crc32c_hw ? "yes" : "no") << "\n";
    return p.supported ? 0 : 2;
}
