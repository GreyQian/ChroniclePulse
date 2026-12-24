cmake_minimum_required(VERSION 3.20)

project(ChroniclePulse
    VERSION 0.1.0
    DESCRIPTION "Linux C++20/23 append-only MPMC broadcast message queue"
    LANGUAGES CXX
)

# Enforce Linux platform for Phase 1
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "ChroniclePulse Phase 1 requires Linux (detected: ${CMAKE_SYSTEM_NAME})")
endif()

# C++ standard option (20 or 23)
set(CHRONICLEPULSE_CXX_STANDARD "20" CACHE STRING "C++ standard (20 or 23)")
set_property(CACHE CHRONICLEPULSE_CXX_STANDARD PROPERTY STRINGS "20" "23")
if(NOT CHRONICLEPULSE_CXX_STANDARD STREQUAL "20" AND NOT CHRONICLEPULSE_CXX_STANDARD STREQUAL "23")
    message(FATAL_ERROR "CHRONICLEPULSE_CXX_STANDARD must be 20 or 23")
endif()

set(CMAKE_CXX_STANDARD ${CHRONICLEPULSE_CXX_STANDARD})
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Modularity & trimmability options (F05, M7)
option(CHRONICLEPULSE_ENABLE_PREHEATER "Enable optional background segment preheater" ON)
option(CHRONICLEPULSE_ENABLE_METRICS "Enable optional lightweight metrics counters" ON)
option(CHRONICLEPULSE_ENABLE_BATCH "Enable optional batch append API" ON)
option(CHRONICLEPULSE_ENABLE_FAULT_INJECTION "Enable test pause/fault injection hooks (OFF for production/benchmarks)" OFF)
option(CHRONICLEPULSE_NATIVE_ARCH "Enable -march=native in Release builds" OFF)

# Sanitizer options
set(CHRONICLEPULSE_SANITIZER "none" CACHE STRING "Sanitizer mode: none, asan_ubsan, tsan")
set_property(CACHE CHRONICLEPULSE_SANITIZER PROPERTY STRINGS "none" "asan_ubsan" "tsan")

# Target toggles (core-only build disables all of these)
option(CHRONICLEPULSE_BUILD_TESTS "Build unit, integration, IPC, and fault tests" ON)
option(CHRONICLEPULSE_BUILD_BENCHMARKS "Build benchmark tools" ON)
option(CHRONICLEPULSE_BUILD_EXAMPLES "Build usage examples" ON)
option(CHRONICLEPULSE_BUILD_TOOLS "Build CLI diagnostic tools" ON)

find_package(Threads REQUIRED)

# Common compiler warning & optimization interface target
add_library(chroniclepulse_build_options INTERFACE)
target_compile_options(chroniclepulse_build_options INTERFACE
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -Wsign-conversion
    -Wshadow
    -Wformat=2
    -Wnon-virtual-dtor
    -Woverloaded-virtual
)

if(CMAKE_BUILD_TYPE STREQUAL "Release" OR CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
    target_compile_options(chroniclepulse_build_options INTERFACE -O3)
    if(CHRONICLEPULSE_NATIVE_ARCH)
        target_compile_options(chroniclepulse_build_options INTERFACE -march=native)
    endif()
endif()

if(CHRONICLEPULSE_SANITIZER STREQUAL "asan_ubsan")
    target_compile_options(chroniclepulse_build_options INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(chroniclepulse_build_options INTERFACE -fsanitize=address,undefined)
elseif(CHRONICLEPULSE_SANITIZER STREQUAL "tsan")
    target_compile_options(chroniclepulse_build_options INTERFACE -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(chroniclepulse_build_options INTERFACE -fsanitize=thread)
elseif(NOT CHRONICLEPULSE_SANITIZER STREQUAL "none")
    message(FATAL_ERROR "Invalid CHRONICLEPULSE_SANITIZER: ${CHRONICLEPULSE_SANITIZER}")
endif()

# Core library sources
set(CHRONICLEPULSE_CORE_SOURCES
    src/core/types.cpp
    src/core/segment.cpp
    src/core/queue_impl.cpp
    src/core/appender.cpp
    src/core/tailer.cpp
    src/index/sparse_index.cpp
    src/checkpoint/checkpoint_store.cpp
    src/preheat/preheater.cpp
    src/storage/crc32c.cpp
    src/storage/filesystem.cpp
    src/storage/file_mapping.cpp
    src/storage/metadata.cpp
    src/sync/ipc_lock.cpp
    src/sync/wait_strategy.cpp
    src/recovery/fault_injection.cpp
    src/platform/platform_probe.cpp
)

add_library(chroniclepulse_core STATIC ${CHRONICLEPULSE_CORE_SOURCES})
add_library(chroniclepulse::core ALIAS chroniclepulse_core)

target_include_directories(chroniclepulse_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(chroniclepulse_core
    PUBLIC
        Threads::Threads
    PRIVATE
        chroniclepulse_build_options
)

target_compile_definitions(chroniclepulse_core
    PUBLIC
        CHRONICLEPULSE_ENABLE_PREHEATER=$<BOOL:${CHRONICLEPULSE_ENABLE_PREHEATER}>
        CHRONICLEPULSE_ENABLE_METRICS=$<BOOL:${CHRONICLEPULSE_ENABLE_METRICS}>
        CHRONICLEPULSE_ENABLE_BATCH=$<BOOL:${CHRONICLEPULSE_ENABLE_BATCH}>
        CHRONICLEPULSE_ENABLE_FAULT_INJECTION=$<BOOL:${CHRONICLEPULSE_ENABLE_FAULT_INJECTION}>
)

# Enable SSE4.2 + PCLMULQDQ CRC32C intrinsics on x86_64 if supported by compiler
include(CheckCXXCompilerFlag)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    check_cxx_compiler_flag("-msse4.2" COMPILER_SUPPORTS_SSE42)
    check_cxx_compiler_flag("-mpclmul" COMPILER_SUPPORTS_PCLMUL)
    if(COMPILER_SUPPORTS_SSE42)
        if(COMPILER_SUPPORTS_PCLMUL)
            set_source_files_properties(src/storage/crc32c.cpp PROPERTIES COMPILE_OPTIONS "-msse4.2;-mpclmul")
            target_compile_definitions(chroniclepulse_core PRIVATE CHRONICLEPULSE_HAS_PCLMUL_CRC32C=1)
        else()
            set_source_files_properties(src/storage/crc32c.cpp PROPERTIES COMPILE_OPTIONS "-msse4.2")
        endif()
        target_compile_definitions(chroniclepulse_core PRIVATE CHRONICLEPULSE_HAS_SSE42_CRC32C=1)
    endif()
endif()

if(CHRONICLEPULSE_BUILD_TOOLS)
    add_executable(cp_probe tools/cp_probe.cpp)
    target_link_libraries(cp_probe PRIVATE chroniclepulse_core chroniclepulse_build_options)

    add_executable(cp_inspect tools/cp_inspect.cpp)
    target_link_libraries(cp_inspect PRIVATE chroniclepulse_core chroniclepulse_build_options)
    target_include_directories(cp_inspect PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
endif()

if(CHRONICLEPULSE_BUILD_EXAMPLES)
    foreach(ex single_thread_basic multithread_mpmc ipc_producer ipc_consumer named_replay_demo forwarder_export_demo)
        add_executable(example_${ex} examples/${ex}.cpp)
        target_link_libraries(example_${ex} PRIVATE chroniclepulse_core chroniclepulse_build_options)
    endforeach()
endif()

if(CHRONICLEPULSE_BUILD_TESTS)
    enable_testing()

    add_executable(f01_probe_worker tests/ipc/f01_probe_worker.cpp)
    target_link_libraries(f01_probe_worker PRIVATE chroniclepulse_core chroniclepulse_build_options)

    add_executable(test_f01_platform tests/unit/test_f01_platform.cpp)
    target_link_libraries(test_f01_platform PRIVATE chroniclepulse_core chroniclepulse_build_options)
    target_include_directories(test_f01_platform PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(test_f01_platform PRIVATE
        CP_F01_WORKER_PATH="$<TARGET_FILE:f01_probe_worker>"
    )
    add_dependencies(test_f01_platform f01_probe_worker)

    if(CHRONICLEPULSE_SANITIZER STREQUAL "tsan")
        add_test(NAME F01_PlatformAndIPC COMMAND setarch ${CMAKE_SYSTEM_PROCESSOR} -R $<TARGET_FILE:test_f01_platform>)
    else()
        add_test(NAME F01_PlatformAndIPC COMMAND $<TARGET_FILE:test_f01_platform>)
    endif()

    add_executable(test_m2_single_segment tests/unit/test_m2_single_segment.cpp)
    target_link_libraries(test_m2_single_segment PRIVATE chroniclepulse_core chroniclepulse_build_options)
    target_include_directories(test_m2_single_segment PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if(CHRONICLEPULSE_SANITIZER STREQUAL "tsan")
        add_test(NAME M2_F02_SingleSegmentAndPublishWindow COMMAND setarch ${CMAKE_SYSTEM_PROCESSOR} -R $<TARGET_FILE:test_m2_single_segment>)
    else()
        add_test(NAME M2_F02_SingleSegmentAndPublishWindow COMMAND $<TARGET_FILE:test_m2_single_segment>)
    endif()

    add_executable(test_m3_segments_index_x03 tests/integration/test_m3_segments_index_x03.cpp)
    target_link_libraries(test_m3_segments_index_x03 PRIVATE chroniclepulse_core chroniclepulse_build_options)
    target_include_directories(test_m3_segments_index_x03 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if(CHRONICLEPULSE_SANITIZER STREQUAL "tsan")
        add_test(NAME M3_F03_X03_SegmentsIndexAndStorageFaults COMMAND setarch ${CMAKE_SYSTEM_PROCESSOR} -R $<TARGET_FILE:test_m3_segments_index_x03>)
    else()
        add_test(NAME M3_F03_X03_SegmentsIndexAndStorageFaults COMMAND $<TARGET_FILE:test_m3_segments_index_x03>)
    endif()

    # M4: Multi-thread MPMC (C01, C03)
    add_executable(test_m4_mpmc_threads tests/integration/test_m4_mpmc_threads.cpp)
    target_link_libraries(test_m4_mpmc_threads PRIVATE chroniclepulse_core chroniclepulse_build_options)
    target_include_directories(test_m4_mpmc_threads PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if(CHRONICLEPULSE_SANITIZER STREQUAL "tsan")
        add_test(NAME M4_C01_C03_MultiThreadMPMC COMMAND setarch ${CMAKE_SYSTEM_PROCESSOR} -R $<TARGET_FILE:test_m4_mpmc_threads>)
    else()
        add_test(NAME M4_C01_C03_MultiThreadMPMC COMMAND $<TARGET_FILE:test_m4_mpmc_threads>)
    endif()

    # M4: Independent multi-process IPC (C02)
    add_executable(m4_ipc_worker tests/ipc/m4_ipc_worker.cpp)
    target_link_libraries(m4_ipc_worker PRIVATE chroniclepulse_core chroniclepulse_build_options)
    target_include_directories(m4_ipc_worker PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)

    add_executable(test_m4_ipc tests/ipc/test_m4_ipc.cpp)
    target_link_libraries(test_m4_ipc PRIVATE chroniclepulse_core chroniclepulse_build_options)
    target_include_directories(test_m4_ipc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(test_m4_ipc PRIVATE
        CP_M4_IPC_WORKER_PATH="$<TARGET_FILE:m4_ipc_worker>"
    )
    add_dependencies(test_m4_ipc m4_ipc_worker)
    if(CHRONICLEPULSE_SANITIZER STREQUAL "tsan")
        add_test(NAME M4_C02_CrossProcessIPC COMMAND setarch ${CMAKE_SYSTEM_PROCESSOR} -R $<TARGET_FILE:test_m4_ipc>)
    else()
        add_test(NAME M4_C02_CrossProcessIPC COMMAND $<TARGET_FILE:test_m4_ipc>)
    endif()

    # M4: Real SIGKILL crash recovery (X01-a/b/c/d)
    add_executable(x01_fault_worker tests/fault/x01_fault_worker.cpp)
    target_link_libraries(x01_fault_worker PRIVATE chroniclepulse_core chroniclepulse_build_options)
    target_include_directories(x01_fault_worker PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)

    add_executable(test_m4_x01_crash tests/fault/test_m4_x01_crash.cpp)
    target_link_libraries(test_m4_x01_crash PRIVATE chroniclepulse_core chroniclepulse_build_options)
    target_include_directories(test_m4_x01_crash PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(test_m4_x01_crash PRIVATE
        CP_X01_FAULT_WORKER_PATH="$<TARGET_FILE:x01_fault_worker>"
    )
    add_dependencies(test_m4_x01_crash x01_fault_worker)
    if(CHRONICLEPULSE_SANITIZER STREQUAL "tsan")
        add_test(NAME M4_X01_RealProcessCrashRecovery COMMAND setarch ${CMAKE_SYSTEM_PROCESSOR} -R $<TARGET_FILE:test_m4_x01_crash>)
    else()
        add_test(NAME M4_X01_RealProcessCrashRecovery COMMAND $<TARGET_FILE:test_m4_x01_crash>)
    endif()

    # M5: Named subscriptions & durable checkpoints (F04, X02)
    add_executable(test_m5_named_f04 tests/integration/test_m5_named_f04.cpp)
    target_link_libraries(test_m5_named_f04 PRIVATE chroniclepulse_core chroniclepulse_build_options)
    target_include_directories(test_m5_named_f04 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if(CHRONICLEPULSE_SANITIZER STREQUAL "tsan")
        add_test(NAME M5_F04_NamedSubscriptions COMMAND setarch ${CMAKE_SYSTEM_PROCESSOR} -R $<TARGET_FILE:test_m5_named_f04>)
    else()
        add_test(NAME M5_F04_NamedSubscriptions COMMAND $<TARGET_FILE:test_m5_named_f04>)
    endif()

    add_executable(x02_ckpt_worker tests/fault/x02_ckpt_worker.cpp)
    target_link_libraries(x02_ckpt_worker PRIVATE chroniclepulse_core chroniclepulse_build_options)
    target_include_directories(x02_ckpt_worker PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)

    add_executable(test_m5_x02_checkpoint_faults tests/fault/test_m5_x02_checkpoint_faults.cpp)
    target_link_libraries(test_m5_x02_checkpoint_faults PRIVATE chroniclepulse_core chroniclepulse_build_options)
    target_include_directories(test_m5_x02_checkpoint_faults PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(test_m5_x02_checkpoint_faults PRIVATE
        CP_X02_CKPT_WORKER_PATH="$<TARGET_FILE:x02_ckpt_worker>"
    )
    add_dependencies(test_m5_x02_checkpoint_faults x02_ckpt_worker)
    if(CHRONICLEPULSE_SANITIZER STREQUAL "tsan")
        add_test(NAME M5_X02_CheckpointCrashRecovery COMMAND setarch ${CMAKE_SYSTEM_PROCESSOR} -R $<TARGET_FILE:test_m5_x02_checkpoint_faults>)
    else()
        add_test(NAME M5_X02_CheckpointCrashRecovery COMMAND $<TARGET_FILE:test_m5_x02_checkpoint_faults>)
    endif()

    # M6: Multi-seed random stress, resource leak checks (fd/vma), and F05 trim/view survival
    add_executable(test_m6_stress_and_resources tests/integration/test_m6_stress_and_resources.cpp)
    target_link_libraries(test_m6_stress_and_resources PRIVATE chroniclepulse_core chroniclepulse_build_options)
    target_include_directories(test_m6_stress_and_resources PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if(CHRONICLEPULSE_SANITIZER STREQUAL "tsan")
        add_test(NAME M6_StressResourcesAndF05Baseline COMMAND setarch ${CMAKE_SYSTEM_PROCESSOR} -R $<TARGET_FILE:test_m6_stress_and_resources>)
    else()
        add_test(NAME M6_StressResourcesAndF05Baseline COMMAND $<TARGET_FILE:test_m6_stress_and_resources>)
    endif()

    # M7: Optimization & counter-example tests (preheater, in-place unwind, batch, wait strategies)
    add_executable(test_m7_optimizations tests/integration/test_m7_optimizations.cpp)
    target_link_libraries(test_m7_optimizations PRIVATE chroniclepulse_core chroniclepulse_build_options)
    target_include_directories(test_m7_optimizations PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if(CHRONICLEPULSE_SANITIZER STREQUAL "tsan")
        add_test(NAME M7_OptimizationsAndCounterExamples COMMAND setarch ${CMAKE_SYSTEM_PROCESSOR} -R $<TARGET_FILE:test_m7_optimizations>)
    else()
        add_test(NAME M7_OptimizationsAndCounterExamples COMMAND $<TARGET_FILE:test_m7_optimizations>)
    endif()

    # V01: Differential CRC32C (3-way PCLMULQDQ vs software) & Raw On-Disk Binary Protocol Audit
    add_executable(test_v01_crc_and_binary_protocol tests/verification/test_v01_crc_and_binary_protocol.cpp)
    target_link_libraries(test_v01_crc_and_binary_protocol PRIVATE chroniclepulse_core chroniclepulse_build_options)
    target_include_directories(test_v01_crc_and_binary_protocol PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if(CHRONICLEPULSE_SANITIZER STREQUAL "tsan")
        add_test(NAME V01_CrcAndBinaryProtocolAudit COMMAND setarch ${CMAKE_SYSTEM_PROCESSOR} -R $<TARGET_FILE:test_v01_crc_and_binary_protocol>)
    else()
        add_test(NAME V01_CrcAndBinaryProtocolAudit COMMAND $<TARGET_FILE:test_v01_crc_and_binary_protocol>)
    endif()

    # V02: Stateful Reference-Model Property-Based Verification (13,000+ randomized transitions)
    add_executable(test_v02_stateful_model_property tests/verification/test_v02_stateful_model_property.cpp)
    target_link_libraries(test_v02_stateful_model_property PRIVATE chroniclepulse_core chroniclepulse_build_options)
    target_include_directories(test_v02_stateful_model_property PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if(CHRONICLEPULSE_SANITIZER STREQUAL "tsan")
        add_test(NAME V02_StatefulModelPropertyCheck COMMAND setarch ${CMAKE_SYSTEM_PROCESSOR} -R $<TARGET_FILE:test_v02_stateful_model_property>)
    else()
        add_test(NAME V02_StatefulModelPropertyCheck COMMAND $<TARGET_FILE:test_v02_stateful_model_property>)
    endif()

    # V03: Sweep-Line Real-Time Linearizability, BiasedPin Cross-Thread Lifetime & Metrics Overflow
    add_executable(test_v03_linearizability_and_lifetime tests/verification/test_v03_linearizability_and_lifetime.cpp)
    target_link_libraries(test_v03_linearizability_and_lifetime PRIVATE chroniclepulse_core chroniclepulse_build_options)
    target_include_directories(test_v03_linearizability_and_lifetime PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if(CHRONICLEPULSE_SANITIZER STREQUAL "tsan")
        add_test(NAME V03_LinearizabilityLifetimeAndMetrics COMMAND setarch ${CMAKE_SYSTEM_PROCESSOR} -R $<TARGET_FILE:test_v03_linearizability_and_lifetime>)
    else()
        add_test(NAME V03_LinearizabilityLifetimeAndMetrics COMMAND $<TARGET_FILE:test_v03_linearizability_and_lifetime>)
    endif()

    # V04: Multi-Process Flat-Combining + IPC + Repeated Random SIGKILL Chaos Storm
    add_executable(v04_chaos_worker tests/verification/v04_chaos_worker.cpp)
    target_link_libraries(v04_chaos_worker PRIVATE chroniclepulse_core chroniclepulse_build_options)
    target_include_directories(v04_chaos_worker PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)

    add_executable(test_v04_multiprocess_chaos tests/verification/test_v04_multiprocess_chaos.cpp)
    target_link_libraries(test_v04_multiprocess_chaos PRIVATE chroniclepulse_core chroniclepulse_build_options)
    target_include_directories(test_v04_multiprocess_chaos PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(test_v04_multiprocess_chaos PRIVATE
        CP_V04_CHAOS_WORKER_PATH="$<TARGET_FILE:v04_chaos_worker>"
    )
    add_dependencies(test_v04_multiprocess_chaos v04_chaos_worker)
    if(CHRONICLEPULSE_SANITIZER STREQUAL "tsan")
        add_test(NAME V04_MultiProcessChaosAndSigkillStorm COMMAND setarch ${CMAKE_SYSTEM_PROCESSOR} -R $<TARGET_FILE:test_v04_multiprocess_chaos>)
    else()
        add_test(NAME V04_MultiProcessChaosAndSigkillStorm COMMAND $<TARGET_FILE:test_v04_multiprocess_chaos>)
    endif()

    # CTest labels for fast/integration/ipc/fault/stress/verification grouping
    set_tests_properties(F01_PlatformAndIPC M2_F02_SingleSegmentAndPublishWindow V01_CrcAndBinaryProtocolAudit PROPERTIES LABELS "fast;unit;verification")
    set_tests_properties(M3_F03_X03_SegmentsIndexAndStorageFaults M4_C01_C03_MultiThreadMPMC M5_F04_NamedSubscriptions M7_OptimizationsAndCounterExamples PROPERTIES LABELS "integration")
    set_tests_properties(V02_StatefulModelPropertyCheck V03_LinearizabilityLifetimeAndMetrics PROPERTIES LABELS "verification;property;linearizability")
    set_tests_properties(M4_C02_CrossProcessIPC PROPERTIES LABELS "ipc")
    set_tests_properties(M4_X01_RealProcessCrashRecovery M5_X02_CheckpointCrashRecovery V04_MultiProcessChaosAndSigkillStorm PROPERTIES LABELS "fault;chaos;verification")
    set_tests_properties(M6_StressResourcesAndF05Baseline PROPERTIES LABELS "stress;resources")
endif()

if(CHRONICLEPULSE_BUILD_BENCHMARKS)
    add_executable(cp_bench_worker benchmarks/bench_worker.cpp)
    target_link_libraries(cp_bench_worker PRIVATE chroniclepulse_core chroniclepulse_build_options)

    add_executable(cp_bench benchmarks/bench_main.cpp)
    target_link_libraries(cp_bench PRIVATE chroniclepulse_core chroniclepulse_build_options)
    target_compile_definitions(cp_bench PRIVATE
        CP_BENCH_WORKER_PATH="$<TARGET_FILE:cp_bench_worker>"
    )
    add_dependencies(cp_bench cp_bench_worker)
endif()
