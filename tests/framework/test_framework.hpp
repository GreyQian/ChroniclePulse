#pragma once

#include "chroniclepulse/types.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iostream>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace chroniclepulse::test {

struct TestCase {
    std::string name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> tests;
    return tests;
}

struct Registrar {
    Registrar(std::string name, std::function<void()> fn) {
        registry().push_back(TestCase{std::move(name), std::move(fn)});
    }
};

struct TestFailure : public std::runtime_error {
    using std::runtime_error::runtime_error;
};

inline uint64_t& global_seed() {
    static uint64_t seed = 0xC0FFEE1234567890ULL;
    return seed;
}

inline uint64_t count_segment_files(const std::filesystem::path& queue_dir) {
    uint64_t count = 0;
    std::error_code ec;
    auto seg_dir = queue_dir / "segments";
    if (!std::filesystem::exists(seg_dir, ec)) {
        return 0;
    }
    for (const auto& entry : std::filesystem::directory_iterator(seg_dir, ec)) {
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        auto name = entry.path().filename().string();
        if (name.rfind("seg_", 0) == 0 && name.size() > 4 &&
            name.compare(name.size() - 4, 4, ".cpq") == 0) {
            ++count;
        }
    }
    return count;
}

class TempDir {
public:
    explicit TempDir(std::string_view prefix = "cp_test") {
        static std::atomic<uint64_t> counter{0};
        auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        std::ostringstream oss;
        oss << prefix << "_" << ::getpid() << "_" << now << "_" << counter.fetch_add(1);
        path_ = std::filesystem::temp_directory_path() / oss.str();
        std::filesystem::create_directories(path_);
    }

    ~TempDir() {
        if (!keep_ && !path_.empty()) {
            std::error_code ec;
            // Restore write permissions in case a test chmod'd something to 0555/0444.
            for (const auto& entry : std::filesystem::recursive_directory_iterator(
                     path_, std::filesystem::directory_options::skip_permission_denied, ec)) {
                std::filesystem::permissions(entry.path(),
                                             std::filesystem::perms::owner_all,
                                             std::filesystem::perm_options::add,
                                             ec);
            }
            std::filesystem::permissions(path_,
                                         std::filesystem::perms::owner_all,
                                         std::filesystem::perm_options::add,
                                         ec);
            std::filesystem::remove_all(path_, ec);
        }
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
    void keep_on_exit(bool keep = true) noexcept { keep_ = keep; }

private:
    std::filesystem::path path_;
    bool keep_ = false;
};

struct ChildProcess {
    pid_t pid = -1;

    [[nodiscard]] bool valid() const noexcept { return pid > 0; }

    int wait_exit() {
        if (pid <= 0) {
            return -1;
        }
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0) {
            if (errno != EINTR) {
                return -1;
            }
        }
        pid = -1;
        if (WIFEXITED(status)) {
            return WEXITSTATUS(status);
        }
        if (WIFSIGNALED(status)) {
            return 128 + WTERMSIG(status);
        }
        return -1;
    }

    void kill_sigkill() {
        if (pid > 0) {
            ::kill(pid, SIGKILL);
        }
    }
};

inline ChildProcess spawn_exec(const std::string& exe_path,
                               const std::vector<std::string>& args) {
    std::vector<char*> argv;
    argv.reserve(args.size() + 2);
    argv.push_back(const_cast<char*>(exe_path.c_str()));
    for (const auto& a : args) {
        argv.push_back(const_cast<char*>(a.c_str()));
    }
    argv.push_back(nullptr);

    pid_t pid = ::fork();
    if (pid < 0) {
        throw TestFailure("fork() failed: " + std::string(std::strerror(errno)));
    }
    if (pid == 0) {
        ::execv(exe_path.c_str(), argv.data());
        std::cerr << "execv failed for " << exe_path << ": " << std::strerror(errno) << "\n";
        ::_exit(127);
    }
    return ChildProcess{pid};
}

inline int run_all_tests(int argc, char** argv) {
    std::string filter;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "--seed" && i + 1 < argc) {
            global_seed() = std::stoull(argv[++i]);
        } else if (arg == "--filter" && i + 1 < argc) {
            filter = argv[++i];
        }
    }

    std::cout << "[ChroniclePulse Test Runner] seed=" << global_seed() << "\n";
    int passed = 0;
    int failed = 0;

    for (const auto& tc : registry()) {
        if (!filter.empty() && tc.name.find(filter) == std::string::npos) {
            continue;
        }
        std::cout << "[ RUN      ] " << tc.name << std::flush;
        auto t0 = std::chrono::steady_clock::now();
        try {
            tc.fn();
            auto dt_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
            std::cout << "  ... PASS (" << dt_ms << " ms)\n";
            ++passed;
        } catch (const std::exception& ex) {
            std::cout << "  ... FAIL\n    " << ex.what() << "\n";
            ++failed;
        } catch (...) {
            std::cout << "  ... FAIL (unknown exception)\n";
            ++failed;
        }
    }

    std::cout << "[ SUMMARY  ] passed=" << passed << ", failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}

}  // namespace chroniclepulse::test

#define CP_CONCAT_INNER(a, b) a##b
#define CP_CONCAT(a, b) CP_CONCAT_INNER(a, b)

#define CP_TEST(name)                                                              \
    static void CP_CONCAT(cp_test_fn_, __LINE__)();                                \
    static ::chroniclepulse::test::Registrar CP_CONCAT(cp_test_reg_, __LINE__)(    \
        #name, &CP_CONCAT(cp_test_fn_, __LINE__));                                 \
    static void CP_CONCAT(cp_test_fn_, __LINE__)()

#define CP_REQUIRE(cond)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::ostringstream cp_oss_;                                            \
            cp_oss_ << __FILE__ << ":" << __LINE__ << ": requirement failed: "     \
                    << #cond;                                                      \
            throw ::chroniclepulse::test::TestFailure(cp_oss_.str());              \
        }                                                                          \
    } while (false)

#define CP_REQUIRE_EQ(lhs, rhs)                                                    \
    do {                                                                           \
        auto cp_lhs_ = (lhs);                                                      \
        auto cp_rhs_ = (rhs);                                                      \
        if (!(cp_lhs_ == cp_rhs_)) {                                               \
            std::ostringstream cp_oss_;                                            \
            cp_oss_ << __FILE__ << ":" << __LINE__ << ": expected " << #lhs        \
                    << " == " << #rhs << " (got " << cp_lhs_ << " vs " << cp_rhs_  \
                    << ")";                                                        \
            throw ::chroniclepulse::test::TestFailure(cp_oss_.str());              \
        }                                                                          \
    } while (false)

#define CP_REQUIRE_OK(res)                                                         \
    do {                                                                           \
        const auto& cp_res_ = (res);                                               \
        if (!cp_res_.ok()) {                                                       \
            std::ostringstream cp_oss_;                                            \
            cp_oss_ << __FILE__ << ":" << __LINE__ << ": expected Ok for " << #res \
                    << ", got " << cp_res_.status().to_string();                   \
            throw ::chroniclepulse::test::TestFailure(cp_oss_.str());              \
        }                                                                          \
    } while (false)

#define CP_REQUIRE_ERR(res, expected_code)                                         \
    do {                                                                           \
        const auto& cp_res_ = (res);                                               \
        if (cp_res_.ok() || cp_res_.error_code() != (expected_code)) {             \
            std::ostringstream cp_oss_;                                            \
            cp_oss_ << __FILE__ << ":" << __LINE__ << ": expected error "          \
                    << ::chroniclepulse::error_code_name(expected_code)            \
                    << " for " << #res << ", got "                                 \
                    << (cp_res_.ok() ? std::string("Ok")                           \
                                     : cp_res_.status().to_string());              \
            throw ::chroniclepulse::test::TestFailure(cp_oss_.str());              \
        }                                                                          \
    } while (false)

#define CP_TEST_MAIN()                                                             \
    int main(int argc, char** argv) {                                              \
        return ::chroniclepulse::test::run_all_tests(argc, argv);                  \
    }
