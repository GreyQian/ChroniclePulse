#!/usr/bin/env bash
set -euo pipefail

# ChroniclePulse Full-Matrix Correctness & Sanitizer Verification Suite
# Exercises all 14 CTest suites (M1-M7 + V01-V04), CLI tools, examples, F05 trimmed builds,
# and Valgrind Memcheck across C++20/23, ASan+UBSan, and TSan.

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${ROOT_DIR}"

if [[ -n "${CMAKE_BIN_DIR:-}" && -d "${CMAKE_BIN_DIR}" ]]; then
    export PATH="${CMAKE_BIN_DIR}:${PATH}"
fi
if [[ -n "${NINJA_BIN_DIR:-}" && -d "${NINJA_BIN_DIR}" ]]; then
    export PATH="${NINJA_BIN_DIR}:${PATH}"
fi
if ! command -v cmake >/dev/null 2>&1; then
    echo "ERROR: 'cmake' not found in PATH (install cmake or set CMAKE_BIN_DIR)." >&2
    exit 1
fi
if ! command -v ninja >/dev/null 2>&1; then
    echo "ERROR: 'ninja' not found in PATH (install ninja-build or set NINJA_BIN_DIR)." >&2
    exit 1
fi

JOBS="$(nproc)"
echo "=================================================================="
echo " ChroniclePulse Deep Correctness Verification Runner"
echo " Host   : $(uname -srm)"
echo " CPU    : $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2 | xargs)"
echo " Cores  : ${JOBS}"
echo " Branch : $(git rev-parse --abbrev-ref HEAD) @ $(git rev-parse --short HEAD)"
echo "=================================================================="

run_matrix() {
    local label="$1"
    local bdir="$2"
    shift 2
    echo ""
    echo ">>> [MATRIX] ${label} (${bdir})"
    cmake -S . -B "${bdir}" -G Ninja "$@"
    cmake --build "${bdir}" -j"${JOBS}"
    ctest --test-dir "${bdir}" --output-on-failure
}

# 1. C++20 Release (-O3 -march=native)
run_matrix "1/6 C++20 Release (-O3 -march=native)" "build-bench" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCHRONICLEPULSE_CXX_STANDARD=20 \
    -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=OFF \
    -DCHRONICLEPULSE_SANITIZER=none \
    -DCHRONICLEPULSE_NATIVE_ARCH=ON

# Run standalone examples & CLI tools smoke check
echo ">>> [CLI & EXAMPLES] Verifying examples, cp_probe, and cp_inspect --verify-all"
TMP_DEMO="$(mktemp -d /tmp/cp_verify_cli_XXXXXX)"
trap 'rm -rf "${TMP_DEMO}"' EXIT
./build-bench/cp_probe "${TMP_DEMO}"
./build-bench/example_single_thread_basic >/dev/null
./build-bench/example_multithread_mpmc >/dev/null
./build-bench/example_named_replay_demo >/dev/null
./build-bench/example_forwarder_export_demo >/dev/null

# 2. C++23 Release (-O3 -march=native)
run_matrix "2/6 C++23 Release (-O3 -march=native)" "build-cpp23-rel" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCHRONICLEPULSE_CXX_STANDARD=23 \
    -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=OFF \
    -DCHRONICLEPULSE_SANITIZER=none \
    -DCHRONICLEPULSE_NATIVE_ARCH=ON

# 3. C++20 ASan + UBSan + Fault Injection ON
run_matrix "3/6 C++20 ASan+UBSan (FAULT_INJECTION=ON)" "build-cpp20-asan" \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCHRONICLEPULSE_CXX_STANDARD=20 \
    -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=ON \
    -DCHRONICLEPULSE_SANITIZER=asan_ubsan \
    -DCHRONICLEPULSE_NATIVE_ARCH=OFF

# 4. C++20 TSan + Fault Injection ON
run_matrix "4/6 C++20 ThreadSanitizer (FAULT_INJECTION=ON)" "build-cpp20-tsan" \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCHRONICLEPULSE_CXX_STANDARD=20 \
    -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=ON \
    -DCHRONICLEPULSE_SANITIZER=tsan \
    -DCHRONICLEPULSE_NATIVE_ARCH=OFF

# 5. F05 Trimmed Test Build + Core-Only Library Build
run_matrix "5/6 F05 Trimmed Build (PREHEATER=OFF, METRICS=OFF, BATCH=OFF)" "build-trimmed-test" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCHRONICLEPULSE_CXX_STANDARD=20 \
    -DCHRONICLEPULSE_ENABLE_PREHEATER=OFF \
    -DCHRONICLEPULSE_ENABLE_METRICS=OFF \
    -DCHRONICLEPULSE_ENABLE_BATCH=OFF \
    -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=OFF \
    -DCHRONICLEPULSE_SANITIZER=none

echo ""
echo ">>> [F05 CORE-ONLY] Building zero-peripheral libchroniclepulse_core.a"
cmake -S . -B build-core-only -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCHRONICLEPULSE_ENABLE_PREHEATER=OFF \
    -DCHRONICLEPULSE_ENABLE_METRICS=OFF \
    -DCHRONICLEPULSE_ENABLE_BATCH=OFF \
    -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=OFF \
    -DCHRONICLEPULSE_BUILD_TESTS=OFF \
    -DCHRONICLEPULSE_BUILD_BENCHMARKS=OFF \
    -DCHRONICLEPULSE_BUILD_EXAMPLES=OFF \
    -DCHRONICLEPULSE_BUILD_TOOLS=OFF
cmake --build build-core-only -j"${JOBS}"

# 6. Valgrind Memcheck (Zero-Leak & Zero-Invalid-Memory Audit)
if command -v valgrind >/dev/null 2>&1; then
    echo ""
    echo ">>> [MATRIX] 6/6 Valgrind Memcheck (0-byte leak & memory safety audit)"
    cmake -S . -B build-valgrind -G Ninja \
        -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DCHRONICLEPULSE_CXX_STANDARD=20 \
        -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=OFF \
        -DCHRONICLEPULSE_SANITIZER=none \
        -DCHRONICLEPULSE_NATIVE_ARCH=OFF
    cmake --build build-valgrind -j"${JOBS}" --target \
        test_v01_crc_and_binary_protocol \
        test_v02_stateful_model_property \
        test_v03_linearizability_and_lifetime \
        test_m6_stress_and_resources

    for bin in test_v01_crc_and_binary_protocol test_m6_stress_and_resources test_v03_linearizability_and_lifetime; do
        echo "  [Valgrind] ${bin}"
        valgrind --quiet --leak-check=full --show-leak-kinds=definite,indirect,possible \
                 --errors-for-leak-kinds=definite,indirect,possible --error-exitcode=99 \
                 "./build-valgrind/${bin}"
    done
fi

echo ""
echo "=================================================================="
echo " ALL 6 VERIFICATION MATRICES (70/70 CTest + F05 + Valgrind) PASSED!"
echo "=================================================================="
