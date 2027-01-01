include(CTest)
if(BUILD_TESTING)
    add_executable(test_mpi_active_clock_policy heartbeat/test_mpi_active_clock_policy.c)
    target_include_directories(test_mpi_active_clock_policy PRIVATE ${PROJECT_SOURCE_DIR}/include)
    target_compile_options(test_mpi_active_clock_policy PRIVATE -UNDEBUG)
    target_link_libraries(test_mpi_active_clock_policy PRIVATE m)
    add_test(NAME test_mpi_active_clock_policy COMMAND test_mpi_active_clock_policy)
    add_executable(test_heartbeat_detach_policy heartbeat/test_heartbeat_detach_policy.c)
    target_include_directories(test_heartbeat_detach_policy PRIVATE ${PROJECT_SOURCE_DIR}/include)
    target_compile_options(test_heartbeat_detach_policy PRIVATE -UNDEBUG)
    add_test(NAME test_heartbeat_detach_policy COMMAND test_heartbeat_detach_policy)
    if(CMAKE_SYSTEM_NAME MATCHES "Linux")
        add_test(NAME test_darwin_attach_controller_mock
            COMMAND ${CMAKE_COMMAND} -E env CC=${CMAKE_C_COMPILER}
                bash ${CMAKE_CURRENT_SOURCE_DIR}/darwin_controller_mock/run.sh)
        set_tests_properties(test_darwin_attach_controller_mock PROPERTIES TIMEOUT 30)

        add_test(NAME test_filesystem_stat_stop_guard
            COMMAND ${CMAKE_COMMAND} -E env CC=${CMAKE_C_COMPILER}
                bash ${CMAKE_CURRENT_SOURCE_DIR}/filesystem_stat_guard/run.sh)
        set_tests_properties(test_filesystem_stat_stop_guard PROPERTIES TIMEOUT 30)
        if(PEAK_GUM_PEAK_PC_API_AVAILABLE)
            find_path(_peak_guard_gum_include frida-gum.h
                HINTS ${FRIDA_GUM_INCLUDE_DIRS} NO_DEFAULT_PATH)
            if(NOT _peak_guard_gum_include)
                message(FATAL_ERROR "The guard lifecycle test requires the configured Gum header")
            endif()
            add_test(NAME test_filesystem_stat_controller_fork
                COMMAND ${CMAKE_COMMAND} -E env
                    CC=${CMAKE_C_COMPILER}
                    PEAK_GUARD_GUM_INCLUDE=${_peak_guard_gum_include}
                    PEAK_GUARD_SYSTEM_PROCESSOR=${CMAKE_SYSTEM_PROCESSOR}
                    bash ${CMAKE_CURRENT_SOURCE_DIR}/filesystem_stat_guard/run_controller_integration.sh)
            set_tests_properties(test_filesystem_stat_controller_fork PROPERTIES TIMEOUT 60)
        endif()
    endif()
    include(CheckCCompilerFlag)
    option(PEAK_BUILD_DYNAMIC_LIB_TESTS "Build dynamic dlopen/Python extension tests" ON)

    # Find or download blas only for tests
    find_package(BLAS)
    if(NOT BLAS_FOUND)
        if(NOT PEAK_FETCH_DEPS)
            message(FATAL_ERROR
                "BLAS is required for this test suite. Install BLAS or set "
                "PEAK_FETCH_DEPS=ON to fetch the test-only OpenBLAS copy.")
        endif()
        message(STATUS "Building OpenBLAS")
        include(${PROJECT_SOURCE_DIR}/cmake/openblas.cmake)
        fetch_openblas(
            ${PROJECT_SOURCE_DIR}/cmake
            ${PROJECT_BINARY_DIR}/openblas
            )
        set(BLAS_LIBRARIES ${PROJECT_BINARY_DIR}/openblas/lib/libopenblas.a)
    endif()

    find_package(LAPACK)
    if(NOT LAPACK_FOUND AND NOT BLAS_FOUND)
        message(STATUS "Use OpenBLAS for LAPACK")
        set(BLAS_LIBRARIES ${PROJECT_BINARY_DIR}/openblas/lib/libopenblas.a)
        set(LAPACK_LIBRARIES ${PROJECT_BINARY_DIR}/openblas/lib/libopenblas.a)
    elseif(NOT LAPACK_FOUND)
        if(NOT PEAK_FETCH_DEPS)
            message(FATAL_ERROR
                "LAPACK is required for this test suite. Install LAPACK or set "
                "PEAK_FETCH_DEPS=ON to fetch the test-only OpenBLAS copy.")
        endif()
        message(STATUS "Building OpenBLAS for LAPACK")
        include(${PROJECT_SOURCE_DIR}/cmake/openblas.cmake)
        fetch_openblas(
            ${PROJECT_SOURCE_DIR}/cmake
            ${PROJECT_BINARY_DIR}/openblas
            )
        set(LAPACK_LIBRARIES ${PROJECT_BINARY_DIR}/openblas/lib/libopenblas.a)
    endif()

    find_package(OpenMP)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_subdirectory(attach)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
       _peak_effective_gum_provider STREQUAL "auto-patched-devkit")
        add_executable(test_gum_gslice_fork gum_fork/test_gslice.c)
        target_include_directories(test_gum_gslice_fork PRIVATE ${FRIDA_GUM_INCLUDE_DIRS})
        target_compile_options(test_gum_gslice_fork PRIVATE -UNDEBUG)
        target_link_options(test_gum_gslice_fork PRIVATE
            "LINKER:--wrap=_frida_g_mutex_lock")
        target_link_libraries(test_gum_gslice_fork PRIVATE
            ${FRIDA_GUM_LIBRARIES} Threads::Threads ${DL_LIBRARY}
            ${RT_LIBRARY} ${RESOLV_LIBRARY} ${M_LIBRARY})
        add_test(NAME test_gum_gslice_fork COMMAND test_gum_gslice_fork)
        set_tests_properties(test_gum_gslice_fork PROPERTIES TIMEOUT 15)
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
       CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
        if(PEAK_GUM_PEAK_EXACT_ATTACH_API_AVAILABLE)
            add_executable(test_gum_cfi_record gum_cfi/test_record.c)
            target_include_directories(test_gum_cfi_record PRIVATE
                ${FRIDA_GUM_INCLUDE_DIRS} ${PROJECT_SOURCE_DIR}/cmake/peak-gum)
            target_compile_options(test_gum_cfi_record PRIVATE -UNDEBUG)
            target_link_libraries(test_gum_cfi_record PRIVATE
                ${FRIDA_GUM_LIBRARIES} Threads::Threads ${DL_LIBRARY}
                ${RT_LIBRARY} ${RESOLV_LIBRARY} ${M_LIBRARY})
            add_test(NAME test_gum_cfi_record COMMAND test_gum_cfi_record)
        endif()
        add_test(NAME test_gum_low_gap_classifier
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/gum_low_gap/run_classifier.py
                --cc ${CMAKE_C_COMPILER}
                --build-dir ${CMAKE_CURRENT_BINARY_DIR}/gum_low_gap_classifier)
        set_tests_properties(test_gum_low_gap_classifier PROPERTIES TIMEOUT 150)
    endif()
    if(PEAK_CUDA_ENABLED)
        include_directories(${PEAK_CUDA_INCLUDE_DIRS})
    endif()

    if(CMAKE_SYSTEM_NAME MATCHES "Linux")
        set(PRELOAD_VAR "LD_PRELOAD=${PROJECT_BINARY_DIR}/src/libpeak.so")
    elseif(CMAKE_SYSTEM_NAME MATCHES "Darwin")
        set(PRELOAD_VAR "DYLD_INSERT_LIBRARIES=${PROJECT_BINARY_DIR}/src/libpeak.dylib")
    endif()

    set(HEARTBEAT_OFF_ENV "PEAK_HEARTBEAT_INTERVAL=0")
    set(HEARTBEAT_ON_ENV "PEAK_HEARTBEAT_INTERVAL=0.1")

    add_test(NAME test_gum_mutation_allowlist
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/static_checks/check_gum_mutation_allowlist.py
                ${PROJECT_SOURCE_DIR})
    set_tests_properties(test_gum_mutation_allowlist
        PROPERTIES
            PASS_REGULAR_EXPRESSION "gum_mutation_allowlist_ok")

    add_test(NAME test_mpi_report_transport_nonblocking
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/static_checks/check_mpi_report_transport_nonblocking.py
                ${PROJECT_SOURCE_DIR})
    set_tests_properties(test_mpi_report_transport_nonblocking
        PROPERTIES
            PASS_REGULAR_EXPRESSION "mpi_report_transport_nonblocking_ok")

    add_test(NAME test_run_expect_exit_self_test
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/test_run_expect_exit.py)
    set_tests_properties(test_run_expect_exit_self_test
        PROPERTIES
            PASS_REGULAR_EXPRESSION "run_expect_exit_self_test_ok")

    add_test(NAME test_header_guard_style
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/static_checks/check_header_guard_style.py
                ${PROJECT_SOURCE_DIR})
    set_tests_properties(test_header_guard_style
        PROPERTIES
            PASS_REGULAR_EXPRESSION "header_guard_style_ok")

    add_test(NAME test_cmake_portability
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/static_checks/check_test_cmake_portability.py
                ${PROJECT_SOURCE_DIR})
    set_tests_properties(test_cmake_portability
        PROPERTIES
            PASS_REGULAR_EXPRESSION "test_cmake_portability_ok")

    add_test(NAME test_cuda_capability_contract
        COMMAND ${CMAKE_COMMAND}
                -DPEAK_SOURCE_ROOT=${PROJECT_SOURCE_DIR}
                -P ${PROJECT_SOURCE_DIR}/test/cuda/test_cuda_capability_contract.cmake)
    set_tests_properties(test_cuda_capability_contract
        PROPERTIES PASS_REGULAR_EXPRESSION "cuda_capability_contract_ok")

    add_test(NAME test_mpi_lifecycle_checker_policy
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/test_mpi_lifecycle_checker_policy.py)
    set_tests_properties(test_mpi_lifecycle_checker_policy
        PROPERTIES
            PASS_REGULAR_EXPRESSION "mpi_lifecycle_checker_policy_ok")

    add_test(NAME test_mpi_lifecycle_synthetic_stats_diagnostics
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                --synthetic-stats-diagnostics)
    set_tests_properties(test_mpi_lifecycle_synthetic_stats_diagnostics
        PROPERTIES
            PASS_REGULAR_EXPRESSION "mpi_lifecycle_synthetic_stats_diagnostics_ok")

    add_executable(test_cuda_profiler_state
        cuda_profiler_state_test.cpp
        ${PROJECT_SOURCE_DIR}/src/cuda_profiler_state.cpp)
    target_include_directories(test_cuda_profiler_state PRIVATE
        ${PROJECT_SOURCE_DIR}/include)
    target_link_libraries(test_cuda_profiler_state PRIVATE Threads::Threads)
    add_test(NAME test_cuda_profiler_state COMMAND test_cuda_profiler_state)
    set_tests_properties(test_cuda_profiler_state
        PROPERTIES
            PASS_REGULAR_EXPRESSION "cuda_profiler_state_test_ok"
            TIMEOUT 10)

    add_executable(test_cuda_identity_cache_benchmark
        cuda_identity_cache_benchmark.cpp
        ${PROJECT_SOURCE_DIR}/src/cuda_profiler_state.cpp)
    target_include_directories(test_cuda_identity_cache_benchmark PRIVATE
        ${PROJECT_SOURCE_DIR}/include)
    target_link_libraries(test_cuda_identity_cache_benchmark
        PRIVATE Threads::Threads)
    add_test(NAME test_cuda_identity_cache_benchmark
        COMMAND test_cuda_identity_cache_benchmark)
    set_tests_properties(test_cuda_identity_cache_benchmark
        PROPERTIES
            PASS_REGULAR_EXPRESSION "cuda_identity_cache_benchmark_ok"
            LABELS "benchmark")

    if(CMAKE_SYSTEM_NAME MATCHES "Linux" AND CMAKE_READELF)
        add_test(NAME test_peak_shared_unwinder
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/static_checks/check_peak_shared_unwinder.py
                    --readelf ${CMAKE_READELF}
                    --library $<TARGET_FILE:peak>
                    --compiler-id ${CMAKE_CXX_COMPILER_ID})
        set_tests_properties(test_peak_shared_unwinder
            PROPERTIES
                PASS_REGULAR_EXPRESSION "peak_shared_unwinder_ok")
    endif()

    add_executable(test_report_maxima
        report/test_report_maxima.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/report_maxima.c)
    target_include_directories(test_report_maxima PRIVATE
        ${PROJECT_SOURCE_DIR}/include)
    add_test(NAME test_report_maxima COMMAND test_report_maxima)
    set_tests_properties(test_report_maxima
        PROPERTIES
            PASS_REGULAR_EXPRESSION "report_maxima_test_ok")

    add_executable(test_report_model
        report/test_report_model.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/report_model.c)
    target_include_directories(test_report_model PRIVATE
        ${PROJECT_SOURCE_DIR}/include)
    add_test(NAME test_report_model COMMAND test_report_model)
    set_tests_properties(test_report_model
        PROPERTIES
            PASS_REGULAR_EXPRESSION "report_model_test_ok")

    add_executable(test_report_snapshot
        report/test_report_snapshot.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/report_snapshot.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/report_model.c
        ${PROJECT_SOURCE_DIR}/src/logging.c)
    target_include_directories(test_report_snapshot PRIVATE
        ${PROJECT_SOURCE_DIR}/include)
    target_compile_options(test_report_snapshot PRIVATE -UNDEBUG)
    target_link_libraries(test_report_snapshot PRIVATE Threads::Threads)
    add_test(NAME test_report_snapshot COMMAND test_report_snapshot)
    set_tests_properties(test_report_snapshot
        PROPERTIES
            PASS_REGULAR_EXPRESSION "report_snapshot_test_ok")

    if(CMAKE_SYSTEM_NAME MATCHES "Linux")
        add_executable(test_uncompiled_backend_gating
            report/test_uncompiled_backend_gating.c)
        set_target_properties(test_uncompiled_backend_gating
            PROPERTIES ENABLE_EXPORTS ON)
        target_link_libraries(test_uncompiled_backend_gating
            PRIVATE ${CMAKE_DL_LIBS})
        add_test(NAME test_uncompiled_cuda_backend_fail_open
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                    --exit-code 0
                    --stdout-regex "failed_mask=0x4 runtime_active=0 heartbeat_started=0"
                    --stderr-regex "requested CUDA backend is not compiled into this PEAK build"
                    --stderr-count-regex "disabling non-critical profiler subsystem"
                    --stderr-count 1
                    -- $<TARGET_FILE:test_uncompiled_backend_gating>)
        set_tests_properties(test_uncompiled_cuda_backend_fail_open
            PROPERTIES
                ENVIRONMENT "PEAK_GPU_MONITOR_ALL=1;PEAK_TEST_HIDE_COMPILED_CUDA=1;${PRELOAD_VAR}"
                TIMEOUT 15)

        add_test(NAME test_uncompiled_strict_mutation_capability
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                    --exit-code 0
                    --stdout-regex "failed_mask=0x2 runtime_active=1 heartbeat_started=0"
                    --stderr-regex "Profiler capability \\[strict-mutation\\]: requested=1 compiled=0 active=0 partial=1 retained=0 failed=1"
                    -- $<TARGET_FILE:test_uncompiled_backend_gating>)
        set_tests_properties(test_uncompiled_strict_mutation_capability
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=main;PEAK_HEARTBEAT_INTERVAL=0.1;PEAK_TEXT_OUTPUT=1;PEAK_VERBOSITY=info;PEAK_TEST_HIDE_COMPILED_STRICT_MUTATION=1;${PRELOAD_VAR}"
                TIMEOUT 15)
    endif()

    add_executable(test_report_snapshot_cxx_link
        report/test_report_snapshot_cxx_link.cpp
        ${PROJECT_SOURCE_DIR}/src/general_listener/report_snapshot.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/report_model.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/report_maxima.c
        ${PROJECT_SOURCE_DIR}/src/logging.c)
    target_include_directories(test_report_snapshot_cxx_link PRIVATE
        ${PROJECT_SOURCE_DIR}/include)
    target_link_libraries(test_report_snapshot_cxx_link PRIVATE Threads::Threads)
    add_test(NAME test_report_snapshot_cxx_link
        COMMAND test_report_snapshot_cxx_link)
    set_tests_properties(test_report_snapshot_cxx_link
        PROPERTIES
            PASS_REGULAR_EXPRESSION "report_snapshot_cxx_link_test_ok")

    add_executable(test_report_formatter
        report/test_report_formatter.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/output_identity.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/report_formatter.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/report_snapshot.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/report_model.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/runtime_config.c
        ${PROJECT_SOURCE_DIR}/src/utils/env_parser.c
        ${PROJECT_SOURCE_DIR}/src/logging.c)
    target_include_directories(test_report_formatter PRIVATE
        ${PROJECT_SOURCE_DIR}/include
        ${PROJECT_SOURCE_DIR}/include/utils)
    target_compile_options(test_report_formatter PRIVATE -UNDEBUG)
    target_compile_definitions(test_report_formatter PRIVATE PEAK_ENABLE_TEST_HOOKS=1)
    target_link_libraries(test_report_formatter PRIVATE Threads::Threads ${RT_LIBRARY})
    add_test(NAME test_report_formatter COMMAND test_report_formatter)
    set_tests_properties(test_report_formatter
        PROPERTIES
            PASS_REGULAR_EXPRESSION "report_formatter_test_ok")

    add_executable(test_socket_report_transport
        report/test_socket_report_transport.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/socket_report_transport.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/report_snapshot.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/report_model.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/report_maxima.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/runtime_config.c
        ${PROJECT_SOURCE_DIR}/src/utils/env_parser.c
        ${PROJECT_SOURCE_DIR}/src/logging.c)
    target_compile_definitions(test_socket_report_transport PRIVATE
        PEAK_ENABLE_TEST_HOOKS=1)
    target_include_directories(test_socket_report_transport PRIVATE
        ${PROJECT_SOURCE_DIR}/include
        ${PROJECT_SOURCE_DIR}/include/utils
        ${FRIDA_GUM_INCLUDE_DIRS})
    target_link_libraries(test_socket_report_transport PRIVATE
        Threads::Threads
        ${RT_LIBRARY}
        ${M_LIBRARY})
    if(MPI_FOUND)
        target_link_libraries(test_socket_report_transport PRIVATE MPI::MPI_C)
    endif()
    add_test(NAME test_socket_report_transport
        COMMAND test_socket_report_transport)
    set_tests_properties(test_socket_report_transport
        PROPERTIES
            # A test-only startup grace isolates peer launch from protocol
            # timing. This cap includes the deterministic two-second
            # pre-connect regression delay and failed-child cleanup.
            TIMEOUT 60
            PASS_REGULAR_EXPRESSION "socket_report_transport_test_ok")

    add_executable(test_mpi_report_request_lifetime
        report/test_mpi_report_request_lifetime.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/mpi_report_transport.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/output_identity.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/report_formatter.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/report_snapshot.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/report_model.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/report_maxima.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/runtime_config.c
        ${PROJECT_SOURCE_DIR}/src/utils/env_parser.c
        ${PROJECT_SOURCE_DIR}/src/utils/timing.c
        ${PROJECT_SOURCE_DIR}/src/logging.c)
    target_compile_definitions(test_mpi_report_request_lifetime PRIVATE
        HAVE_MPI=1
        PEAK_ENABLE_TEST_HOOKS=1
        PEAK_HAVE_MPI_UINT64_T=1)
    target_include_directories(test_mpi_report_request_lifetime BEFORE PRIVATE
        ${PROJECT_SOURCE_DIR}/test/report/fake_mpi
        ${PROJECT_SOURCE_DIR}/include
        ${PROJECT_SOURCE_DIR}/include/utils
        ${FRIDA_GUM_INCLUDE_DIRS})
    target_link_libraries(test_mpi_report_request_lifetime PRIVATE
        Threads::Threads
        ${RT_LIBRARY}
        ${M_LIBRARY})
    add_test(NAME test_mpi_report_request_lifetime
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                --exit-code 0
                --stderr-regex "disabling non-critical profiler subsystem"
                --stderr-count-regex "disabling non-critical profiler subsystem"
                --stderr-count 1
                -- $<TARGET_FILE:test_mpi_report_request_lifetime>)
    set_tests_properties(test_mpi_report_request_lifetime
        PROPERTIES
            TIMEOUT 30)

    add_executable(test_mpi_teardown_guard
        report/test_mpi_teardown_guard.c
        ${PROJECT_SOURCE_DIR}/src/mpi_teardown_guard.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/runtime_config.c
        ${PROJECT_SOURCE_DIR}/src/utils/env_parser.c
        ${PROJECT_SOURCE_DIR}/src/utils/timing.c
        ${PROJECT_SOURCE_DIR}/src/logging.c)
    target_compile_definitions(test_mpi_teardown_guard PRIVATE
        HAVE_MPI=1
        PEAK_ENABLE_TEST_HOOKS=1)
    target_include_directories(test_mpi_teardown_guard BEFORE PRIVATE
        ${PROJECT_SOURCE_DIR}/test/report/fake_mpi
        ${PROJECT_SOURCE_DIR}/include
        ${PROJECT_SOURCE_DIR}/include/utils)
    target_link_libraries(test_mpi_teardown_guard PRIVATE
        Threads::Threads
        ${RT_LIBRARY})
    add_test(NAME test_mpi_teardown_guard COMMAND test_mpi_teardown_guard)
    set_tests_properties(test_mpi_teardown_guard
        PROPERTIES
            TIMEOUT 30
            PASS_REGULAR_EXPRESSION
                "mpi_teardown_guard_test_ok success=11 failure_paths=10")

    add_executable(test_runtime_config
        report/test_runtime_config.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/runtime_config.c
        ${PROJECT_SOURCE_DIR}/src/utils/env_parser.c
        ${PROJECT_SOURCE_DIR}/src/logging.c)
    target_include_directories(test_runtime_config PRIVATE
        ${PROJECT_SOURCE_DIR}/include
        ${PROJECT_SOURCE_DIR}/include/utils)
    target_compile_definitions(test_runtime_config PRIVATE
        PEAK_RUNTIME_CONFIG_TEST_MUTABLE_ENV=1
        PEAK_ENABLE_TEST_HOOKS=1)
    target_link_libraries(test_runtime_config PRIVATE Threads::Threads)
    add_test(NAME test_runtime_config COMMAND test_runtime_config)
    set_tests_properties(test_runtime_config
        PROPERTIES
            PASS_REGULAR_EXPRESSION "runtime_config_test_ok")
    add_test(NAME test_runtime_config_detach_empty_warning
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                --exit-code 0
                --stderr-regex "invalid PEAK_DETACH_COUNT=; using 0 calls"
                --stderr-count-regex "invalid PEAK_DETACH_COUNT=; using 0 calls"
                --stderr-count 1
                -- $<TARGET_FILE:test_runtime_config> detach-empty-warning)
    add_test(NAME test_runtime_config_timeout_fallback_warnings
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                --exit-code 0
                --stderr-regex "(?s)invalid PEAK_OUTPUT_AGGREGATION_TIMEOUT_MS=junk; using 60000 milliseconds.*invalid PEAK_OUTPUT_AGGREGATION_RELEASE_TIMEOUT_MS=junk; using 340000 milliseconds.*invalid PEAK_MPI_REPORT_RELEASE_TIMEOUT_MS=junk; using 180000 milliseconds"
                --stderr-count-regex "invalid PEAK_(OUTPUT_AGGREGATION_TIMEOUT_MS|OUTPUT_AGGREGATION_RELEASE_TIMEOUT_MS|MPI_REPORT_RELEASE_TIMEOUT_MS)=junk"
                --stderr-count 3
                -- $<TARGET_FILE:test_runtime_config> timeout-warning)
    add_test(NAME test_runtime_config_timeout_raise_warning
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                --exit-code 0
                --stderr-regex "PEAK_OUTPUT_AGGREGATION_RELEASE_TIMEOUT_MS=100 is below required minimum 4510 milliseconds; using 4510 milliseconds"
                --stderr-count-regex "PEAK_OUTPUT_AGGREGATION_RELEASE_TIMEOUT_MS=100 is below required minimum 4510 milliseconds"
                --stderr-count 1
                -- $<TARGET_FILE:test_runtime_config> timeout-raise-warning)

    add_executable(test_numeric_env_parser
        utils/test_numeric_env_parser.c
        ${PROJECT_SOURCE_DIR}/src/utils/env_parser.c
        ${PROJECT_SOURCE_DIR}/src/logging.c)
    target_include_directories(test_numeric_env_parser PRIVATE
        ${PROJECT_SOURCE_DIR}/include
        ${PROJECT_SOURCE_DIR}/include/utils)
    target_link_libraries(test_numeric_env_parser PRIVATE Threads::Threads)
    add_test(NAME test_numeric_env_parser COMMAND test_numeric_env_parser)
    set_tests_properties(test_numeric_env_parser
        PROPERTIES PASS_REGULAR_EXPRESSION "numeric_env_parser_test_ok")
    check_c_compiler_flag("-mlong-double-64" PEAK_HAVE_LONG_DOUBLE_64_FLAG)
    if(PEAK_HAVE_LONG_DOUBLE_64_FLAG)
        add_executable(test_numeric_env_parser_long_double_64
            utils/test_numeric_env_parser.c
            ${PROJECT_SOURCE_DIR}/src/utils/env_parser.c
            ${PROJECT_SOURCE_DIR}/src/logging.c)
        target_include_directories(test_numeric_env_parser_long_double_64 PRIVATE
            ${PROJECT_SOURCE_DIR}/include
            ${PROJECT_SOURCE_DIR}/include/utils)
        target_compile_options(test_numeric_env_parser_long_double_64 PRIVATE
            -mlong-double-64
            -fsanitize=undefined,float-cast-overflow
            -fno-sanitize-recover=all)
        target_link_options(test_numeric_env_parser_long_double_64 PRIVATE
            -fsanitize=undefined,float-cast-overflow
            -fno-sanitize-recover=all)
        target_link_libraries(test_numeric_env_parser_long_double_64
            PRIVATE Threads::Threads)
        add_test(NAME test_numeric_env_parser_long_double_64
            COMMAND test_numeric_env_parser_long_double_64)
    endif()
    add_executable(test_env_parser_header_cxx
        utils/test_env_parser_header_cxx.cpp)
    target_include_directories(test_env_parser_header_cxx PRIVATE
        ${PROJECT_SOURCE_DIR}/include
        ${PROJECT_SOURCE_DIR}/include/utils)
    add_test(NAME test_env_parser_header_cxx COMMAND test_env_parser_header_cxx)
    add_test(NAME test_numeric_env_parser_single_warning
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                --exit-code 0
                --stderr-regex "invalid PEAK_HB_MAX_US=junk; using 600000 microseconds"
                --stderr-count-regex "invalid PEAK_HB_MAX_US=junk"
                --stderr-count 1
                -- $<TARGET_FILE:test_numeric_env_parser> warning)
    add_test(NAME test_numeric_env_parser_unset_maximum_warning
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                --exit-code 0
                --stderr-regex "PEAK_HB_MIN_US=600000 requires PEAK_HB_MAX_US >= 600000"
                --stderr-count-regex "PEAK_HB_MIN_US=600000 requires PEAK_HB_MAX_US >= 600000"
                --stderr-count 1
                -- $<TARGET_FILE:test_numeric_env_parser> unset-warning)
    add_test(NAME test_numeric_env_parser_repeated_warning
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                --exit-code 0
                --stderr-regex "invalid PEAK_COST=nan"
                --stderr-count-regex "invalid PEAK_COST=nan"
                --stderr-count 1
                -- $<TARGET_FILE:test_numeric_env_parser> repeated-warning)
    add_test(NAME test_numeric_env_parser_cuda_warning
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                --exit-code 0
                --stderr-regex "invalid PEAK_CUDA_EVENT_POOL_CAPACITY=; using 256 events"
                --stderr-count-regex "invalid PEAK_CUDA_EVENT_POOL_CAPACITY="
                --stderr-count 1
                -- $<TARGET_FILE:test_numeric_env_parser> cuda-warning)
    add_test(NAME test_numeric_env_parser_unsigned_unset
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                --exit-code 0
                --stderr-regex "^$"
                --stderr-count-regex "invalid PEAK_CUDA_EVENT_POOL_CAPACITY="
                --stderr-count 0
                -- $<TARGET_FILE:test_numeric_env_parser> cuda-unset)

    add_executable(test_attach_policy
        report/test_attach_policy.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/attach_policy.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/runtime_config.c
        ${PROJECT_SOURCE_DIR}/src/utils/env_parser.c
        ${PROJECT_SOURCE_DIR}/src/unsafe_gum_prologue.c
        ${PROJECT_SOURCE_DIR}/src/logging.c)
    target_include_directories(test_attach_policy PRIVATE
        ${PROJECT_SOURCE_DIR}/include
        ${PROJECT_SOURCE_DIR}/include/utils
        ${FRIDA_GUM_INCLUDE_DIRS})
    target_compile_options(test_attach_policy PRIVATE -UNDEBUG)
    target_link_libraries(test_attach_policy PRIVATE
        ${FRIDA_GUM_LIBRARIES}
        Threads::Threads
        ${DL_LIBRARY}
        ${RT_LIBRARY}
        ${M_LIBRARY})
    add_test(NAME test_attach_policy COMMAND test_attach_policy)
    set_tests_properties(test_attach_policy
        PROPERTIES
            PASS_REGULAR_EXPRESSION "attach_policy_test_ok")

    add_executable(test_exec_checkpoint_writer
        report/test_exec_checkpoint_writer.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/output_identity.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/exec_checkpoint_writer.c)
    target_include_directories(test_exec_checkpoint_writer PRIVATE
        ${PROJECT_SOURCE_DIR}/include)
    target_link_libraries(test_exec_checkpoint_writer PRIVATE
        Threads::Threads ${RT_LIBRARY})
    add_test(NAME test_exec_checkpoint_writer
        COMMAND test_exec_checkpoint_writer)
    set_tests_properties(test_exec_checkpoint_writer
        PROPERTIES
            PASS_REGULAR_EXPRESSION "exec_checkpoint_writer_test_ok")

    add_executable(test_output_identity
        report/test_output_identity.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/output_identity.c
        ${PROJECT_SOURCE_DIR}/src/general_listener/exec_checkpoint_writer.c)
    target_include_directories(test_output_identity PRIVATE
        ${PROJECT_SOURCE_DIR}/include)
    target_compile_definitions(test_output_identity PRIVATE PEAK_ENABLE_TEST_HOOKS=1)
    target_compile_options(test_output_identity PRIVATE -UNDEBUG)
    target_link_libraries(test_output_identity PRIVATE Threads::Threads ${RT_LIBRARY})

    # These standalone tests compile output_identity.c or
    # socket_report_transport.c directly. On Linux AArch64 their inline raw
    # syscalls need the same assembly primitive linked into libpeak.
    if(CMAKE_SYSTEM_NAME MATCHES "Linux" AND
       CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
        foreach(_peak_raw_syscall_test IN ITEMS
                test_report_formatter
                test_socket_report_transport
                test_mpi_report_request_lifetime
                test_exec_checkpoint_writer
                test_output_identity)
            target_sources(${_peak_raw_syscall_test} PRIVATE
                ${PROJECT_SOURCE_DIR}/cmake/peak-gum/peak_aarch64_raw_syscall.S)
        endforeach()
    endif()

    foreach(_output_identity_case IN ITEMS preinit default template-csv template-bare invalid template-overlong template-expanded-overlong template-raw-overlong-renderable concurrent snapshot entropy-fallback)
        add_test(NAME test_output_identity_${_output_identity_case}
            COMMAND test_output_identity ${_output_identity_case})
        set_tests_properties(test_output_identity_${_output_identity_case}
            PROPERTIES PASS_REGULAR_EXPRESSION "output_identity_test_ok")
    endforeach()

    add_test(NAME test_exec_checkpoint_output_contract
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/static_checks/check_exec_checkpoint_output_contract.py
                ${PROJECT_SOURCE_DIR})
    set_tests_properties(test_exec_checkpoint_output_contract
        PROPERTIES PASS_REGULAR_EXPRESSION "exec_checkpoint_output_contract_ok")

    add_test(NAME test_general_listener_layout
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/static_checks/check_general_listener_layout.py
                ${PROJECT_SOURCE_DIR})
    set_tests_properties(test_general_listener_layout
        PROPERTIES
            PASS_REGULAR_EXPRESSION "general_listener_layout_ok")

    add_test(NAME test_general_listener_hotpath
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/static_checks/check_general_listener_hotpath.py
                ${PROJECT_SOURCE_DIR})
    set_tests_properties(test_general_listener_hotpath
        PROPERTIES
            PASS_REGULAR_EXPRESSION "general_listener_hotpath_ok")

    add_test(NAME test_cuda_interceptor_consistency
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/static_checks/check_cuda_interceptor_consistency.py
                ${PROJECT_SOURCE_DIR})
    set_tests_properties(test_cuda_interceptor_consistency
        PROPERTIES
            PASS_REGULAR_EXPRESSION "cuda_interceptor_consistency_ok")

    if(CMAKE_SYSTEM_NAME MATCHES "Linux" AND CMAKE_NM)
        set(_peak_linux_behavior_contract_args
            ${PROJECT_SOURCE_DIR}
            --library $<TARGET_FILE:peak>
            --nm ${CMAKE_NM})
        add_test(NAME test_linux_behavior_contract
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/static_checks/check_linux_behavior_contract.py
                    ${_peak_linux_behavior_contract_args})
        set_tests_properties(test_linux_behavior_contract
            PROPERTIES
                PASS_REGULAR_EXPRESSION "linux_behavior_contract_ok")
    endif()

    add_test(NAME test_arm_detach_support
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/static_checks/check_arm_detach_support.py
                ${PROJECT_SOURCE_DIR})
    set_tests_properties(test_arm_detach_support
        PROPERTIES
            PASS_REGULAR_EXPRESSION "arm_detach_support_ok")

    add_test(NAME test_detach_lifecycle_invariants
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/static_checks/check_detach_lifecycle_invariants.py
                ${PROJECT_SOURCE_DIR})
    set_tests_properties(test_detach_lifecycle_invariants
        PROPERTIES
            PASS_REGULAR_EXPRESSION "detach_lifecycle_invariants_ok")

    add_test(NAME test_detach_helper_ptrace_stop_wait
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/static_checks/check_detach_helper_ptrace_stop_wait.py
                ${PROJECT_SOURCE_DIR})
    set_tests_properties(test_detach_helper_ptrace_stop_wait
        PROPERTIES
            PASS_REGULAR_EXPRESSION "detach_helper_ptrace_stop_wait_ok")

    add_test(NAME test_detach_helper_install_layout
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/static_checks/check_detach_helper_install_layout.py
                ${PROJECT_SOURCE_DIR})
    set_tests_properties(test_detach_helper_install_layout
        PROPERTIES
            PASS_REGULAR_EXPRESSION "detach_helper_install_layout_ok")

    if(TARGET peak_detach_helper AND PEAK_GUM_PEAK_PC_API_AVAILABLE AND
       CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
       CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64|aarch64|arm64|ARM64)$")
        add_executable(test_preload_wait_children
            detach_runtime/test_preload_wait_children.c)
        target_compile_options(test_preload_wait_children PRIVATE -O0)
        target_link_libraries(test_preload_wait_children PRIVATE Threads::Threads)
        set_target_properties(test_preload_wait_children PROPERTIES ENABLE_EXPORTS ON)
        add_dependencies(test_preload_wait_children peak peak_detach_helper)
        add_test(NAME test_preload_wait_children
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/detach_runtime/check_preload_wait_children.py
                    $<TARGET_FILE:peak> $<TARGET_FILE:test_preload_wait_children>)
        set_tests_properties(test_preload_wait_children PROPERTIES TIMEOUT 50)
        add_test(NAME test_preload_wait_children_signal_init_failure
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/detach_runtime/check_preload_wait_children.py
                    $<TARGET_FILE:peak> $<TARGET_FILE:test_preload_wait_children>
                    --fail-signal-init)
        set_tests_properties(test_preload_wait_children_signal_init_failure PROPERTIES TIMEOUT 15)

        add_executable(test_preload_fork_controller
            detach_runtime/test_preload_fork_controller.c)
        target_link_libraries(test_preload_fork_controller PRIVATE Threads::Threads)
        set_target_properties(test_preload_fork_controller PROPERTIES ENABLE_EXPORTS ON)
        add_dependencies(test_preload_fork_controller peak peak_detach_helper)
        add_test(NAME test_preload_fork_controller
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/detach_runtime/check_preload_fork_controller.py
                    $<TARGET_FILE:peak> $<TARGET_FILE:test_preload_fork_controller>)
        set_tests_properties(test_preload_fork_controller PROPERTIES TIMEOUT 50)

        add_executable(test_preload_fork_memory detach_runtime/test_preload_fork_memory.c)
        set_target_properties(test_preload_fork_memory PROPERTIES ENABLE_EXPORTS ON)
        add_dependencies(test_preload_fork_memory peak)
        add_test(NAME test_preload_fork_memory
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/detach_runtime/check_preload_fork_memory.py
                    $<TARGET_FILE:peak> $<TARGET_FILE:test_preload_fork_memory>)
        set_tests_properties(test_preload_fork_memory PROPERTIES TIMEOUT 12)

        add_executable(test_fork_wait_budget detach_runtime/fork_wait_budget.c)
        set_target_properties(test_fork_wait_budget PROPERTIES ENABLE_EXPORTS ON)
        add_dependencies(test_fork_wait_budget peak)
        add_test(NAME test_fork_wait_budget
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/detach_runtime/run_fork_wait_budget.py
                    --library $<TARGET_FILE:peak>
                    --executable $<TARGET_FILE:test_fork_wait_budget> --check-debit)
        set_tests_properties(test_fork_wait_budget PROPERTIES TIMEOUT 15)

        add_library(test_preload_fork_module_gate_dso MODULE
            detach_runtime/test_preload_fork_module_gate.c)
        target_compile_definitions(test_preload_fork_module_gate_dso
            PRIVATE PEAK_FORK_MODULE_GATE_DSO)
        add_executable(test_preload_fork_module_gate
            detach_runtime/test_preload_fork_module_gate.c)
        target_link_libraries(test_preload_fork_module_gate
            PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
        set_target_properties(test_preload_fork_module_gate PROPERTIES ENABLE_EXPORTS ON)
        add_dependencies(test_preload_fork_module_gate
            test_preload_fork_module_gate_dso peak peak_detach_helper)
        add_test(NAME test_preload_fork_module_gate
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/detach_runtime/check_preload_fork_module_gate.py
                    $<TARGET_FILE:peak> $<TARGET_FILE:test_preload_fork_module_gate>
                    $<TARGET_FILE:test_preload_fork_module_gate_dso>)
        set_tests_properties(test_preload_fork_module_gate PROPERTIES TIMEOUT 20)
    endif()

    if(TARGET peak_detach_helper)
        add_test(NAME test_detach_helper_self_test
            COMMAND $<TARGET_FILE:peak_detach_helper> --self-test)
        set_tests_properties(test_detach_helper_self_test
            PROPERTIES
                PASS_REGULAR_EXPRESSION "peak_detach_helper_self_test_ok")
        if(CMAKE_SYSTEM_NAME MATCHES "Linux")
            add_test(NAME test_detach_helper_self_test_preloaded
                COMMAND $<TARGET_FILE:peak_detach_helper> --self-test)
            set_tests_properties(test_detach_helper_self_test_preloaded
                PROPERTIES
                    ENVIRONMENT "LD_PRELOAD=$<TARGET_FILE:peak>;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_TARGET=peak_detach_hot_target"
                    PASS_REGULAR_EXPRESSION "peak_detach_helper_self_test_ok"
                    FAIL_REGULAR_EXPRESSION "PEAK Library|overhead calibration|Estimated overhead")
        endif()

        add_test(NAME test_detach_helper_ptrace_stop_wait_unit
            COMMAND $<TARGET_FILE:test_detach_helper_ptrace_stop_wait>)
        set_tests_properties(test_detach_helper_ptrace_stop_wait_unit
            PROPERTIES
                TIMEOUT 2
                PASS_REGULAR_EXPRESSION "detach_helper_ptrace_stop_wait_unit_ok")

        add_test(NAME test_detach_helper_native_release
            COMMAND $<TARGET_FILE:test_detach_helper_native_release>)
        set_tests_properties(test_detach_helper_native_release
            PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)

        add_test(NAME test_detach_helper_release_unit
            COMMAND $<TARGET_FILE:test_detach_helper_release>)
        set_tests_properties(test_detach_helper_release_unit
            PROPERTIES
                TIMEOUT 2
                PASS_REGULAR_EXPRESSION "detach_helper_release_ok")
    endif()

    configure_file(${PROJECT_SOURCE_DIR}/test/data/blas_symbols.conf ${PROJECT_BINARY_DIR}/test/data/blas_symbols.conf COPYONLY)
    set(PEAK_TARGET_CONFIG_PATH ${PROJECT_BINARY_DIR}/test/data/blas_symbols.conf)

    add_subdirectory(utils)
    add_subdirectory(exec_chain)
    add_subdirectory(detach_controller)
    add_subdirectory(detach_runtime)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
       CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
        check_c_compiler_flag("-fcf-protection=none" PEAK_HAVE_NO_CF_PROTECTION_FLAG)
        if(PEAK_HAVE_NO_CF_PROTECTION_FLAG)
            # These naked fixtures require exact entry bytes: an inserted CET
            # landing pad moves their backedges outside the intended patch span.
            target_compile_options(test_unsafe_gum_prologue PRIVATE -fcf-protection=none)
        endif()
    endif()
    add_subdirectory(dlopen_controller)
    add_subdirectory(symbol_resolution)
    add_subdirectory(jit)
    if(CMAKE_SYSTEM_NAME MATCHES "Linux")
        add_test(NAME test_unsafe_gum_prologue_policy_unit
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_unsafe_gum_prologue_policy)
        set_tests_properties(test_unsafe_gum_prologue_policy_unit
            PROPERTIES
                PASS_REGULAR_EXPRESSION "unsafe_gum_prologue_policy_unit_ok")

        set(UNSAFE_GUM_PROLOGUE_GUARD_CASES)
        set(UNSAFE_GUM_PROLOGUE_CONSERVATIVE_GUARD_CASES)
        set(UNSAFE_GUM_PROLOGUE_ALLOWED_CASES)
        set(UNSAFE_GUM_PROLOGUE_CONSERVATIVE_ALLOWED_CASES)
        set(UNSAFE_GUM_PROLOGUE_NO_POLICY_SKIP_CASES)
        set(UNSAFE_GUM_PROLOGUE_OVERRIDE_CASES)
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
            list(APPEND UNSAFE_GUM_PROLOGUE_GUARD_CASES
                "x86_dl_inc|peak_unsafe_gum_x86_dl_inc_target"
                "x86_dl_inc_rax_base|peak_unsafe_gum_x86_dl_inc_rax_base_target"
                "x86_dl_add|peak_unsafe_gum_x86_dl_add_target"
                "x86_edx_inc|peak_unsafe_gum_x86_edx_inc_target"
                "x86_edx_add|peak_unsafe_gum_x86_edx_add_target"
                "x86_dl_sub_zero|peak_unsafe_gum_x86_dl_sub_zero_target"
                "x86_edx_sub_zero|peak_unsafe_gum_x86_edx_sub_zero_target"
                "x86_dl_mov_zero|peak_unsafe_gum_x86_dl_mov_zero_target"
                "x86_rdx_xor|peak_unsafe_gum_x86_rdx_xor_target"
                "x86_edx_mov|peak_unsafe_gum_x86_edx_mov_target")
            list(APPEND UNSAFE_GUM_PROLOGUE_CONSERVATIVE_GUARD_CASES
                "x86_high_movabs|peak_unsafe_gum_x86_high_movabs_target"
                "x86_ret_byte_immediate|peak_unsafe_gum_x86_ret_byte_immediate_target")
            list(APPEND UNSAFE_GUM_PROLOGUE_ALLOWED_CASES
                "x86_plain_immediate|peak_unsafe_gum_x86_plain_immediate_target"
                "x86_high_movabs_benign|peak_unsafe_gum_x86_high_movabs_benign_target"
                "x86_long_copy_safe|peak_unsafe_gum_x86_long_copy_safe_target"
                "x86_dl_dead|peak_unsafe_gum_x86_dl_dead_target"
                "x86_rdx_dead|peak_unsafe_gum_x86_rdx_dead_target")
            list(APPEND UNSAFE_GUM_PROLOGUE_CONSERVATIVE_ALLOWED_CASES
                "x86_plain_immediate|peak_unsafe_gum_x86_plain_immediate_target"
                "x86_high_movabs_benign|peak_unsafe_gum_x86_high_movabs_benign_target"
                "x86_long_copy_safe|peak_unsafe_gum_x86_long_copy_safe_target"
                "x86_dl_dead|peak_unsafe_gum_x86_dl_dead_target"
                "x86_rdx_dead|peak_unsafe_gum_x86_rdx_dead_target")
            list(APPEND UNSAFE_GUM_PROLOGUE_OVERRIDE_CASES
                "x86_dl_inc|peak_unsafe_gum_x86_dl_inc_target|72"
                "x86_dl_inc_rax_base|peak_unsafe_gum_x86_dl_inc_rax_base_target|72"
                "x86_dl_add|peak_unsafe_gum_x86_dl_add_target|72"
                "x86_edx_inc|peak_unsafe_gum_x86_edx_inc_target|72"
                "x86_edx_add|peak_unsafe_gum_x86_edx_add_target|72"
                "x86_dl_sub_zero|peak_unsafe_gum_x86_dl_sub_zero_target|72"
                "x86_edx_sub_zero|peak_unsafe_gum_x86_edx_sub_zero_target|72"
                "x86_dl_mov_zero|peak_unsafe_gum_x86_dl_mov_zero_target|72")
        elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
            list(APPEND UNSAFE_GUM_PROLOGUE_ALLOWED_CASES
                "arm64_ip_counter|peak_unsafe_gum_arm64_ip_counter_target"
                "arm64_ip_x17_counter|peak_unsafe_gum_arm64_ip_x17_counter_target")
            list(APPEND UNSAFE_GUM_PROLOGUE_NO_POLICY_SKIP_CASES
                "arm64_ip_cursor|peak_unsafe_gum_arm64_ip_cursor_target")
            list(APPEND UNSAFE_GUM_PROLOGUE_CONSERVATIVE_ALLOWED_CASES
                "arm64_ip_counter|peak_unsafe_gum_arm64_ip_counter_target"
                "arm64_ip_x17_counter|peak_unsafe_gum_arm64_ip_x17_counter_target")
            list(APPEND UNSAFE_GUM_PROLOGUE_CONSERVATIVE_GUARD_CASES
                "arm64_ip_cursor|peak_unsafe_gum_arm64_ip_cursor_target")
        endif()

        foreach(_unsafe_case IN LISTS UNSAFE_GUM_PROLOGUE_GUARD_CASES)
            string(REPLACE "|" ";" _unsafe_parts "${_unsafe_case}")
            list(GET _unsafe_parts 0 _unsafe_name)
            list(GET _unsafe_parts 1 _unsafe_target)
            add_test(NAME test_unsafe_gum_prologue_guard_${_unsafe_name}
                COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_unsafe_gum_prologue_case.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_unsafe_gum_prologue
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --case ${_unsafe_name}
                    --target ${_unsafe_target}
                    --mode guard)
            set_tests_properties(test_unsafe_gum_prologue_guard_${_unsafe_name}
                PROPERTIES
                    ENVIRONMENT "PEAK_UNSAFE_GUM_PROLOGUE_POLICY=default"
                    PASS_REGULAR_EXPRESSION "unsafe_gum_prologue_guard_check_ok"
                    FAIL_REGULAR_EXPRESSION "unsafe_prologue_mismatch")
        endforeach()

        foreach(_unsafe_case IN LISTS UNSAFE_GUM_PROLOGUE_CONSERVATIVE_GUARD_CASES)
            string(REPLACE "|" ";" _unsafe_parts "${_unsafe_case}")
            list(GET _unsafe_parts 0 _unsafe_name)
            list(GET _unsafe_parts 1 _unsafe_target)
            add_test(NAME test_unsafe_gum_prologue_conservative_guard_${_unsafe_name}
                COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_unsafe_gum_prologue_case.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_unsafe_gum_prologue
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --case ${_unsafe_name}
                    --target ${_unsafe_target}
                    --mode guard)
            set_tests_properties(test_unsafe_gum_prologue_conservative_guard_${_unsafe_name}
                PROPERTIES
                    ENVIRONMENT "PEAK_UNSAFE_GUM_PROLOGUE_POLICY=conservative"
                    PASS_REGULAR_EXPRESSION "unsafe_gum_prologue_guard_check_ok"
                    FAIL_REGULAR_EXPRESSION "unsafe_prologue_mismatch")
        endforeach()

        foreach(_unsafe_case IN LISTS UNSAFE_GUM_PROLOGUE_ALLOWED_CASES)
            string(REPLACE "|" ";" _unsafe_parts "${_unsafe_case}")
            list(GET _unsafe_parts 0 _unsafe_name)
            list(GET _unsafe_parts 1 _unsafe_target)
            add_test(NAME test_unsafe_gum_prologue_default_allows_${_unsafe_name}
                COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_unsafe_gum_prologue_case.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_unsafe_gum_prologue
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --case ${_unsafe_name}
                    --target ${_unsafe_target}
                    --mode default-allows)
            set_tests_properties(test_unsafe_gum_prologue_default_allows_${_unsafe_name}
                PROPERTIES
                    ENVIRONMENT "PEAK_UNSAFE_GUM_PROLOGUE_POLICY=default"
                    PASS_REGULAR_EXPRESSION "unsafe_gum_prologue_default_allows_ok")
        endforeach()

        foreach(_unsafe_case IN LISTS UNSAFE_GUM_PROLOGUE_NO_POLICY_SKIP_CASES)
            string(REPLACE "|" ";" _unsafe_parts "${_unsafe_case}")
            list(GET _unsafe_parts 0 _unsafe_name)
            list(GET _unsafe_parts 1 _unsafe_target)
            add_test(NAME test_unsafe_gum_prologue_default_no_policy_skip_${_unsafe_name}
                COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_unsafe_gum_prologue_case.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_unsafe_gum_prologue
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --case ${_unsafe_name}
                    --target ${_unsafe_target}
                    --mode no-policy-skip)
            set_tests_properties(test_unsafe_gum_prologue_default_no_policy_skip_${_unsafe_name}
                PROPERTIES
                    ENVIRONMENT "PEAK_UNSAFE_GUM_PROLOGUE_POLICY=default"
                    PASS_REGULAR_EXPRESSION "unsafe_gum_prologue_no_policy_skip_ok")
        endforeach()

        foreach(_unsafe_case IN LISTS UNSAFE_GUM_PROLOGUE_CONSERVATIVE_ALLOWED_CASES)
            string(REPLACE "|" ";" _unsafe_parts "${_unsafe_case}")
            list(GET _unsafe_parts 0 _unsafe_name)
            list(GET _unsafe_parts 1 _unsafe_target)
            add_test(NAME test_unsafe_gum_prologue_conservative_allows_${_unsafe_name}
                COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_unsafe_gum_prologue_case.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_unsafe_gum_prologue
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --case ${_unsafe_name}
                    --target ${_unsafe_target}
                    --mode default-allows)
            set_tests_properties(test_unsafe_gum_prologue_conservative_allows_${_unsafe_name}
                PROPERTIES
                    ENVIRONMENT "PEAK_UNSAFE_GUM_PROLOGUE_POLICY=conservative"
                    PASS_REGULAR_EXPRESSION "unsafe_gum_prologue_default_allows_ok")
        endforeach()

        foreach(_unsafe_case IN LISTS UNSAFE_GUM_PROLOGUE_OVERRIDE_CASES)
            string(REPLACE "|" ";" _unsafe_parts "${_unsafe_case}")
            list(GET _unsafe_parts 0 _unsafe_name)
            list(GET _unsafe_parts 1 _unsafe_target)
            list(GET _unsafe_parts 2 _unsafe_expected_byte)
            add_test(NAME test_unsafe_gum_prologue_override_exercises_${_unsafe_name}
                COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_unsafe_gum_prologue_case.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_unsafe_gum_prologue
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --case ${_unsafe_name}
                    --target ${_unsafe_target}
                    --mode override-exercises
                    --expected-byte ${_unsafe_expected_byte})
            set_tests_properties(test_unsafe_gum_prologue_override_exercises_${_unsafe_name}
                PROPERTIES
                    PASS_REGULAR_EXPRESSION "unsafe_gum_prologue_override_exercises_ok")
        endforeach()
    endif()
    if(CMAKE_SYSTEM_NAME MATCHES "Linux" AND
       PEAK_GUM_PEAK_PC_API_AVAILABLE AND
       TARGET peak_detach_helper)
        add_test(NAME test_max_threads_parser
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_max_threads_parser)
        set_tests_properties(test_max_threads_parser
            PROPERTIES
                ENVIRONMENT "${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "max_threads_parser_ok"
                TIMEOUT 20)
        add_test(NAME test_max_threads_parser_warning
            COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                --exit-code 0
                --stderr-regex "invalid PEAK_MAX_NUM_THREADS=junk; using [0-9]+ thread slots"
                --stderr-count-regex "PEAK_MAX_NUM_THREADS=junk"
                --stderr-count 1
                -- ${PROJECT_BINARY_DIR}/test/detach_runtime/test_max_threads_parser warning)
        set_tests_properties(test_max_threads_parser_warning
            PROPERTIES
                ENVIRONMENT "${PRELOAD_VAR}"
                TIMEOUT 20)
        add_test(NAME test_max_threads_parser_empty_warning
            COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                --exit-code 0
                --stderr-regex "invalid PEAK_MAX_NUM_THREADS=; using [0-9]+ thread slots"
                --stderr-count-regex "PEAK_MAX_NUM_THREADS="
                --stderr-count 1
                -- ${PROJECT_BINARY_DIR}/test/detach_runtime/test_max_threads_parser empty-warning)
        set_tests_properties(test_max_threads_parser_empty_warning
            PROPERTIES
                ENVIRONMENT "${PRELOAD_VAR}"
                TIMEOUT 20)

        add_test(NAME test_fastpath_thread_exit_slot_reuse
            COMMAND
                ${PROJECT_BINARY_DIR}/test/detach_runtime/test_fastpath_thread_exit)
        set_tests_properties(test_fastpath_thread_exit_slot_reuse
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_fastpath_thread_exit_target;PEAK_MAX_NUM_THREADS=2;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fastpath_thread_exit_ok"
                FAIL_REGULAR_EXPRESSION "fatal|tracked thread snapshot exceeded|thread id .* exceeds|Gum [^\\r\\n]* failed"
                TIMEOUT 30)

        add_test(NAME test_fastpath_thread_exit_checkpoint_exact_once
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_fastpath_thread_exit)
        set_tests_properties(test_fastpath_thread_exit_checkpoint_exact_once
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_fastpath_thread_exit_target;PEAK_MAX_NUM_THREADS=2;PEAK_TEST_CHECKPOINT_EXACT=1;PEAK_EXEC_CHECKPOINT=1;PEAK_STATSLOG_PATH=${PROJECT_BINARY_DIR}/test/detach_runtime/fastpath-checkpoint;PEAK_STATSLOG_TEMPLATE=${PROJECT_BINARY_DIR}/test/detach_runtime/fastpath-checkpoint-{pid}-{session}.csv;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fastpath_thread_exit_ok"
                FAIL_REGULAR_EXPRESSION "fatal|checkpoint .* mismatch|capture failed|Gum [^\\r\\n]* failed"
                TIMEOUT 30)

        add_test(NAME test_fastpath_thread_exit_zero_capacity_clamped
            COMMAND
                ${PROJECT_BINARY_DIR}/test/detach_runtime/test_fastpath_thread_exit)
        set_tests_properties(test_fastpath_thread_exit_zero_capacity_clamped
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_fastpath_thread_exit_target;PEAK_MAX_NUM_THREADS=0;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fastpath_thread_exit_ok"
                FAIL_REGULAR_EXPRESSION "fatal|tracked thread snapshot exceeded|thread id .* exceeds|Gum [^\\r\\n]* failed"
                TIMEOUT 30)

        add_test(NAME test_fastpath_thread_exit_overflow_capacity_clamped
            COMMAND
                ${PROJECT_BINARY_DIR}/test/detach_runtime/test_fastpath_thread_exit)
        set_tests_properties(test_fastpath_thread_exit_overflow_capacity_clamped
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_fastpath_thread_exit_target;PEAK_MAX_NUM_THREADS=18446744073709551616;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fastpath_thread_exit_ok"
                FAIL_REGULAR_EXPRESSION "fatal|tracked thread snapshot exceeded|thread id .* exceeds|Gum [^\\r\\n]* failed"
                TIMEOUT 30)

        add_test(NAME test_fastpath_thread_exit_slot_publish_failure_drops
            COMMAND
                ${PROJECT_BINARY_DIR}/test/detach_runtime/test_fastpath_thread_exit)
        set_tests_properties(test_fastpath_thread_exit_slot_publish_failure_drops
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_fastpath_thread_exit_target;PEAK_MAX_NUM_THREADS=2;PEAK_TEST_SLOT_PUBLISH_FAILURE=1;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fastpath_thread_exit_ok"
                FAIL_REGULAR_EXPRESSION "fatal|Gum [^\\r\\n]* failed"
                TIMEOUT 30)

        add_test(NAME test_pthread_start_publication_timeout
            COMMAND
                ${PROJECT_BINARY_DIR}/test/detach_runtime/test_fastpath_thread_exit)
        set_tests_properties(test_pthread_start_publication_timeout
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_fastpath_thread_exit_target;PEAK_MAX_NUM_THREADS=2;PEAK_PTHREAD_START_HANDSHAKE_TIMEOUT_MS=10;PEAK_TEST_PTHREAD_START_TIMEOUT=1;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "pthread child metadata publication did not complete after [0-9.]+ ms [(]timeout=10 ms[)].*pthread_start_publication_timeout_ok"
                FAIL_REGULAR_EXPRESSION "fatal|pthread start-timeout.*failed|published late|Gum [^\\r\\n]* failed"
                TIMEOUT 30)

        add_test(NAME test_fastpath_thread_exit_nonwrapper_drops
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_fastpath_thread_exit)
        set_tests_properties(test_fastpath_thread_exit_nonwrapper_drops
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_fastpath_thread_exit_target;PEAK_MAX_NUM_THREADS=2;PEAK_TEST_NONWRAPPER=1;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fastpath_thread_exit_ok"
                FAIL_REGULAR_EXPRESSION "fatal|Gum [^\\r\\n]* failed"
                TIMEOUT 30)

        add_test(NAME test_fastpath_thread_exit_detached_slot_reclamation
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_fastpath_thread_exit)
        set_tests_properties(test_fastpath_thread_exit_detached_slot_reclamation
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_fastpath_thread_exit_target;PEAK_MAX_NUM_THREADS=2;PEAK_TEST_DETACHED_RECLAMATION=1;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fastpath_thread_exit_ok"
                FAIL_REGULAR_EXPRESSION "fatal|detached .* failed|detached .* mismatch|slot was not reclaimed|fast path regressed|Gum [^\\r\\n]* failed"
                TIMEOUT 30)

        add_test(NAME test_pthread_join_detach_slot_race
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_fastpath_thread_exit)
        set_tests_properties(test_pthread_join_detach_slot_race
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_fastpath_thread_exit_target;PEAK_MAX_NUM_THREADS=4;PEAK_TEST_PTHREAD_JOIN_DETACH_RACE=1;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fastpath_thread_exit_ok"
                FAIL_REGULAR_EXPRESSION "fatal|join/detach race .* failed|join/detach race .* mismatch|no native winner|did not capture|not reclaimed|retirement state pending|Gum [^\\r\\n]* failed"
                TIMEOUT 30)

        add_test(NAME test_fastpath_thread_exit_helper_silent
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_fastpath_thread_exit)
        set_tests_properties(test_fastpath_thread_exit_helper_silent
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_fastpath_thread_exit_target;PEAK_MAX_NUM_THREADS=2;PEAK_TEST_HELPER_SILENT=1;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fastpath_thread_exit_ok"
                FAIL_REGULAR_EXPRESSION "fatal|helper contributed|Gum [^\\r\\n]* failed"
                TIMEOUT 30)

        add_test(NAME test_fastpath_thread_exit_generation_aba
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_fastpath_thread_exit)
        set_tests_properties(test_fastpath_thread_exit_generation_aba
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_fastpath_thread_exit_target;PEAK_MAX_NUM_THREADS=2;PEAK_TEST_GENERATION_ABA=1;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fastpath_thread_exit_ok"
                FAIL_REGULAR_EXPRESSION "fatal|stale generation removed|normal join cleanup|Gum [^\\r\\n]* failed"
                TIMEOUT 30)

        add_test(NAME test_fastpath_thread_exit_detach_race
            COMMAND
                ${PROJECT_BINARY_DIR}/test/detach_runtime/test_fastpath_thread_exit)
        set_tests_properties(test_fastpath_thread_exit_detach_race
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_fastpath_thread_exit_target;PEAK_MAX_NUM_THREADS=8;PEAK_ENABLE_PER_TARGET_HEARTBEAT=0;PEAK_ENABLE_GLOBAL_HEARTBEAT=0;PEAK_ENABLE_REATTACH=0;PEAK_COST=0;PEAK_DETACH_COUNT=2;PEAK_HEARTBEAT_INTERVAL=0.001;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_HELPER=/no/such/peak_detach_helper;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fastpath_thread_exit_ok"
                FAIL_REGULAR_EXPRESSION "fatal|tracked thread snapshot exceeded|thread id .* exceeds|Gum [^\\r\\n]* failed"
                TIMEOUT 30)

        add_test(NAME test_fastpath_thread_exit_retired_detach_threshold
            COMMAND
                ${PROJECT_BINARY_DIR}/test/detach_runtime/test_fastpath_thread_exit)
        set_tests_properties(test_fastpath_thread_exit_retired_detach_threshold
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_fastpath_thread_exit_target;PEAK_MAX_NUM_THREADS=3;PEAK_TEST_RETIRED_DETACH_THRESHOLD=1;PEAK_ENABLE_PER_TARGET_HEARTBEAT=0;PEAK_ENABLE_GLOBAL_HEARTBEAT=0;PEAK_ENABLE_REATTACH=0;PEAK_COST=0;PEAK_DETACH_COUNT=10;PEAK_HEARTBEAT_INTERVAL=0.001;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_HELPER=/no/such/peak_detach_helper;PEAK_DETACH_TRACE_PATH=${PROJECT_BINARY_DIR}/test/detach_runtime/fastpath-retired-detach-threshold-trace.csv;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fastpath_thread_exit_ok"
                FAIL_REGULAR_EXPRESSION "fatal|retired detach-count request did not report|Gum [^\\r\\n]* failed"
                TIMEOUT 30)

        add_test(NAME test_fastpath_thread_exit_retired_active_detach_threshold
            COMMAND
                ${PROJECT_BINARY_DIR}/test/detach_runtime/test_fastpath_thread_exit)
        set_tests_properties(test_fastpath_thread_exit_retired_active_detach_threshold
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_fastpath_thread_exit_target;PEAK_MAX_NUM_THREADS=2;PEAK_TEST_RETIRED_ACTIVE_THRESHOLD=1;PEAK_ENABLE_PER_TARGET_HEARTBEAT=0;PEAK_ENABLE_GLOBAL_HEARTBEAT=0;PEAK_ENABLE_REATTACH=0;PEAK_COST=0;PEAK_DETACH_COUNT=10;PEAK_HEARTBEAT_INTERVAL=0.001;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_HELPER=/no/such/peak_detach_helper;PEAK_DETACH_TRACE_PATH=${PROJECT_BINARY_DIR}/test/detach_runtime/fastpath-retired-active-detach-threshold-trace.csv;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fastpath_thread_exit_ok"
                FAIL_REGULAR_EXPRESSION "fatal|retired-plus-active detach-count request did not fire|Gum [^\\r\\n]* failed"
                TIMEOUT 30)

        add_test(NAME test_fastpath_second_listener_fanout
            COMMAND
                ${PROJECT_BINARY_DIR}/test/detach_runtime/test_fastpath_second_listener)
        set_tests_properties(test_fastpath_second_listener_fanout
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_fastpath_second_listener_target;PEAK_MAX_NUM_THREADS=8;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fastpath_second_listener_ok"
                FAIL_REGULAR_EXPRESSION "fan-out mismatch|attach failed|fatal|Gum [^\\r\\n]* failed"
                TIMEOUT 20)

        add_test(NAME test_fastpath_lifetime_handoff
            COMMAND
                ${PROJECT_BINARY_DIR}/test/detach_runtime/test_fastpath_lifetime_handoff)
        set_tests_properties(test_fastpath_lifetime_handoff
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_fastpath_lifetime_handoff_target;PEAK_MAX_NUM_THREADS=8;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fastpath_lifetime_handoff_ok"
                FAIL_REGULAR_EXPRESSION "handoff did not flush|restore failed|fatal|Gum [^\\r\\n]* failed"
                TIMEOUT 20)

        add_test(NAME test_cxx_throw_transparency_native
            COMMAND $<TARGET_FILE:test_cxx_throw_transparency>)
        add_test(NAME test_cxx_throw_transparency_peak
            COMMAND $<TARGET_FILE:test_cxx_throw_transparency>)
        set_tests_properties(test_cxx_throw_transparency_native
            test_cxx_throw_transparency_peak PROPERTIES
                PASS_REGULAR_EXPRESSION "cxx_throw_transparency_ok"
                TIMEOUT 20)
        set_tests_properties(test_cxx_throw_transparency_peak PROPERTIES
            ENVIRONMENT "PEAK_TARGET=peak_cxx_throw_outer,peak_cxx_throw_inner;PEAK_MAX_NUM_THREADS=8;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;PEAK_ENABLE_GLOBAL_HEARTBEAT=0;PEAK_ENABLE_PER_TARGET_HEARTBEAT=0;PEAK_ENABLE_REATTACH=0;PEAK_DETACH_BACKEND=signal;${PRELOAD_VAR}")

        if(TARGET test_unwind_frame_reentry)
            add_test(NAME test_unwind_frame_reentry_native
                COMMAND $<TARGET_FILE:test_unwind_frame_reentry>)
            add_test(NAME test_unwind_frame_reentry_peak
                COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_unwind_frame_reentry.py
                    --application $<TARGET_FILE:test_unwind_frame_reentry>
                    --libpeak $<TARGET_FILE:peak>)
            add_test(NAME test_unwind_frame_release_boundary
                COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/check_unwind_frame_release.py
                    --source ${PROJECT_SOURCE_DIR}/cmake/peak-gum/peak_gum_unwind_frames.inc
                    --cc ${CMAKE_C_COMPILER})
            set_tests_properties(test_unwind_frame_reentry_native
                test_unwind_frame_reentry_peak test_unwind_frame_release_boundary
                PROPERTIES TIMEOUT 10)
        endif()

        if(TARGET test_cxx_throw_late_provider)
            add_test(NAME test_cxx_throw_late_provider_native
                COMMAND $<TARGET_FILE:test_cxx_throw_late_provider>
                    $<TARGET_FILE:cxx_throw_recursive_provider>)
            set_tests_properties(test_cxx_throw_late_provider_native PROPERTIES
                PASS_REGULAR_EXPRESSION "cxx_throw_late_provider_ok" TIMEOUT 10)
            add_test(NAME test_cxx_throw_late_provider_peak
                COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_cxx_throw_loading_check.py
                    --application $<TARGET_FILE:test_cxx_throw_late_provider>
                    --provider $<TARGET_FILE:cxx_throw_recursive_provider>
                    --libpeak $<TARGET_FILE:peak>)
            set_tests_properties(test_cxx_throw_late_provider_peak PROPERTIES
                PASS_REGULAR_EXPRESSION "cxx_throw_late_provider_profiled" TIMEOUT 10)
        endif()

        # Keep the discovered recursive gap visible as a failing test.
        # Labels document the expected failure; they do not invert its result.
        add_test(NAME test_cxx_throw_recursive_native
            COMMAND $<TARGET_FILE:test_cxx_throw_recursive>)
        add_test(NAME test_cxx_throw_recursive_peak_known_failure
            COMMAND $<TARGET_FILE:test_cxx_throw_recursive>)
        set_tests_properties(test_cxx_throw_recursive_native
            test_cxx_throw_recursive_peak_known_failure PROPERTIES TIMEOUT 20)
        set_tests_properties(test_cxx_throw_recursive_native PROPERTIES
            PASS_REGULAR_EXPRESSION "cxx_throw_transparency_ok")
        set_tests_properties(test_cxx_throw_recursive_peak_known_failure PROPERTIES
            LABELS "known-failure;transparency;recursive-unwind"
            ENVIRONMENT "PEAK_TARGET=peak_cxx_throw_outer,peak_cxx_throw_inner,peak_cxx_throw_recursive;PEAK_MAX_NUM_THREADS=8;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;PEAK_ENABLE_GLOBAL_HEARTBEAT=0;PEAK_ENABLE_PER_TARGET_HEARTBEAT=0;PEAK_ENABLE_REATTACH=0;PEAK_DETACH_BACKEND=signal;${PRELOAD_VAR}")

        add_test(NAME test_fastpath_nonlocal_unwind
            COMMAND
                ${PROJECT_BINARY_DIR}/test/detach_runtime/test_fastpath_nonlocal_unwind)
        set_tests_properties(test_fastpath_nonlocal_unwind
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_fastpath_unwind_outer,peak_fastpath_unwind_inner,peak_fastpath_unwind_recursive,peak_fastpath_unwind_escape_outer,peak_fastpath_unwind_generic_escape;PEAK_MAX_NUM_THREADS=4;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fastpath_nonlocal_unwind_ok"
                FAIL_REGULAR_EXPRESSION "result mismatch|did not flush|in-flight callbacks|fatal|Gum [^\\r\\n]* failed"
                TIMEOUT 20)

        add_test(NAME test_hook_state_independent
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_hook_state_independent)
        set_tests_properties(test_hook_state_independent PROPERTIES
            ENVIRONMENT "PEAK_TARGET=peak_hook_state_probe_target;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;${PRELOAD_VAR}"
            PASS_REGULAR_EXPRESSION "hook_state_independent_ok"
            TIMEOUT 10)

        add_test(NAME test_detach_hotloop_strict
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop --threads 4 --seconds 2)
        set_tests_properties(test_detach_hotloop_strict
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_detach_hot_target;PEAK_ENABLE_PER_TARGET_HEARTBEAT=1;PEAK_COST=0.000000000001;PEAK_DETACH_COUNT=1;PEAK_OVERHEAD_RATIO=0.000001;PEAK_HEARTBEAT_INTERVAL=0.005;PEAK_HIBERNATION_CYCLE=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_DETACH_TRACE_PATH=${PROJECT_BINARY_DIR}/test/detach_runtime/hotloop-strict-trace.csv;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "trace_detach_success=1"
                TIMEOUT 20)
        add_test(NAME test_detach_count_calibration_listener_isolation
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_hotloop_trace_check.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --threads 4
                    --seconds 1
                    --startup-delay-seconds 1
                    --samples 1
                    --timeout 45
                    --heartbeat-interval 0
                    --peak-cost 0
                    --detach-count 1
                    --disable-reattach
                    --disable-per-target-heartbeat
                    --detach-backend signal
                    --trace-prefix ${PROJECT_BINARY_DIR}/test/detach_runtime/detach-count-listener-isolation-trace
                    --require-detach-source detach-count
                    --min-detach-request-calls 1
                    --require-detach-count-report-invariant
                    --require-trace-diagnostics)
        set_tests_properties(test_detach_count_calibration_listener_isolation
            PROPERTIES
                PASS_REGULAR_EXPRESSION "hotloop_trace_check_ok"
                TIMEOUT 60)
        add_test(NAME test_detach_hotloop_signal_strict
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop --threads 32 --seconds 3)
        set_tests_properties(test_detach_hotloop_signal_strict
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_detach_hot_target;PEAK_MAX_NUM_THREADS=128;PEAK_ENABLE_PER_TARGET_HEARTBEAT=1;PEAK_ENABLE_GLOBAL_HEARTBEAT=0;PEAK_ENABLE_REATTACH=0;PEAK_COST=0.000000000001;PEAK_DETACH_COUNT=1;PEAK_OVERHEAD_RATIO=0.000001;PEAK_HEARTBEAT_INTERVAL=0.005;PEAK_HIBERNATION_CYCLE=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_HELPER=/no/such/peak_detach_helper;PEAK_DETACH_TRACE_PATH=${PROJECT_BINARY_DIR}/test/detach_runtime/signal-hotloop-trace.csv;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "trace_detach_success=1"
                FAIL_REGULAR_EXPRESSION "not proven safe|leaving listener state alive|fatal|tracked thread snapshot exceeded|thread id .* exceeds|detach helper shutdown failed|timed out draining pending target hook detach/reattach requests|Gum [^\\r\\n]* failed"
                TIMEOUT 45)

        # This is a physical-transition coverage test. With the lock-free
        # callback, issue a lock-free futex wake at the first threshold
        # crossing so transient-thread churn cannot turn scheduling delay into
        # millions of extra pre-detach samples. The callback benchmark below
        # independently enforces steady-state overhead and scaling.
        # On oversubscribed hosts the first stop can consume enough of a
        # six-second budget to preclude the next stop. Give the controller
        # time to admit reattachment under the same 10% budget.
        add_test(NAME test_detach_hotloop_signal_wait_stress_strict
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_hotloop_trace_check.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --threads 32
                    --seconds 15
                    --samples 2
                    --timeout 90
                    --overhead-ratio 0.10
                    --global-overhead-ratio 0.10
                    --global-reattach-factor 0.99
                    --detach-count 1
                    --trace-prefix ${PROJECT_BINARY_DIR}/test/detach_runtime/signal-wait-stress-trace
                    --require-reattach
                    --require-redetach-after-reattach
                    --require-trace-diagnostics
                    --detach-backend signal
                    --spawn-transient-threads
                    --spawner-threads 4
                    --peak-max-threads 256
                    --thread-slack 128
                    --max-reattach-classify-failed 0)
        set_tests_properties(test_detach_hotloop_signal_wait_stress_strict
            PROPERTIES
                PASS_REGULAR_EXPRESSION "hotloop_trace_check_ok"
                SKIP_RETURN_CODE 77
                TIMEOUT 210)

        add_test(NAME test_detach_hotloop_signal_thread_spawn_strict
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                    --threads 8
                    --seconds 3
                    --spawn-transient-threads
                    --spawner-threads 4
                    --require-detach-during-churn)
        set_tests_properties(test_detach_hotloop_signal_thread_spawn_strict
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_detach_hot_target;PEAK_MAX_NUM_THREADS=256;PEAK_ENABLE_PER_TARGET_HEARTBEAT=1;PEAK_ENABLE_GLOBAL_HEARTBEAT=0;PEAK_ENABLE_REATTACH=0;PEAK_COST=0.000000000001;PEAK_DETACH_COUNT=1;PEAK_OVERHEAD_RATIO=0.000001;PEAK_HEARTBEAT_INTERVAL=0.001;PEAK_HIBERNATION_CYCLE=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_HELPER=/no/such/peak_detach_helper;PEAK_DETACH_TRACE_PATH=${PROJECT_BINARY_DIR}/test/detach_runtime/signal-thread-spawn-trace.csv;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "pre_detach_spawn_started=[1-9][0-9]*.*detach_during_churn=1.*detach_observed_spawned_threads=[1-9][0-9]*.*post_detach_spawn=1.*spawned_threads=[1-9][0-9]*.*trace_detach_success=1"
                FAIL_REGULAR_EXPRESSION "not proven safe|leaving listener state alive|fatal|tracked thread snapshot exceeded|thread id .* exceeds|detach helper shutdown failed|timed out draining pending target hook detach/reattach requests|Gum [^\\r\\n]* failed"
                TIMEOUT 60)

        add_test(NAME test_detach_hotloop_signal_blocked_delivery_strict
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                    --signal-blocked-delivery-check
                    --threads 4)
        set_tests_properties(test_detach_hotloop_signal_blocked_delivery_strict
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_detach_hot_target;PEAK_MAX_NUM_THREADS=64;PEAK_ENABLE_PER_TARGET_HEARTBEAT=0;PEAK_ENABLE_GLOBAL_HEARTBEAT=0;PEAK_ENABLE_REATTACH=0;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;PEAK_HIBERNATION_CYCLE=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_HELPER=/no/such/peak_detach_helper;PEAK_DETACH_TRACE_PATH=${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-signal-blocked-delivery-trace.csv;${PRELOAD_VAR}"
                TIMEOUT 30
                PASS_REGULAR_EXPRESSION "signal_blocked_delivery_ok.*blocked_signal_threads=4")

        add_test(NAME test_detach_hotloop_signal_user_collision_strict
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                    --signal-user-collision-check)
        set_tests_properties(test_detach_hotloop_signal_user_collision_strict
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_detach_hot_target;PEAK_MAX_NUM_THREADS=64;PEAK_ENABLE_PER_TARGET_HEARTBEAT=0;PEAK_ENABLE_GLOBAL_HEARTBEAT=0;PEAK_ENABLE_REATTACH=0;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;PEAK_HIBERNATION_CYCLE=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_HELPER=/no/such/peak_detach_helper;PEAK_DETACH_TRACE_PATH=${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-signal-user-collision-trace.csv;${PRELOAD_VAR}"
                TIMEOUT 30
                PASS_REGULAR_EXPRESSION "signal_user_collision_ok.*detach_success=1.*migration_count=[1-9][0-9]*.*handler_preserved=1.*raw_query_protected=1.*raw_query_readonly_failed=1.*mask_preserved=1.*wait_preserved=1.*signalfd_preserved=1.*timer_preserved=1.*mq_migrated=1.*syscall_migrated=1.*worker_calls=[1-9][0-9]*")

        add_test(NAME test_detach_hotloop_signal_forced_collision_strict
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                    --signal-forced-collision-check)
        set_tests_properties(test_detach_hotloop_signal_forced_collision_strict
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_detach_hot_target;PEAK_MAX_NUM_THREADS=64;PEAK_ENABLE_PER_TARGET_HEARTBEAT=0;PEAK_ENABLE_GLOBAL_HEARTBEAT=0;PEAK_ENABLE_REATTACH=0;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;PEAK_HIBERNATION_CYCLE=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_SIGNAL=SIGRTMAX-0;PEAK_DETACH_HELPER=/no/such/peak_detach_helper;PEAK_DETACH_TRACE_PATH=${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-signal-forced-collision-trace.csv;${PRELOAD_VAR}"
                TIMEOUT 30
                PASS_REGULAR_EXPRESSION "signal_forced_collision_ok.*detach_success=1.*migration_count=0.*denied=1.*invalid_pointer_guard=1.*mq_denied=1.*aio_denied=1.*syscall_denied=1.*worker_calls=[1-9][0-9]*")

        add_test(NAME test_detach_hotloop_signal_bad_cookie_strict
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                    --signal-bad-cookie-check)
        set_tests_properties(test_detach_hotloop_signal_bad_cookie_strict
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_detach_hot_target;PEAK_MAX_NUM_THREADS=64;PEAK_ENABLE_PER_TARGET_HEARTBEAT=0;PEAK_ENABLE_GLOBAL_HEARTBEAT=0;PEAK_ENABLE_REATTACH=0;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;PEAK_HIBERNATION_CYCLE=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_HELPER=/no/such/peak_detach_helper;PEAK_DETACH_TRACE_PATH=${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-signal-bad-cookie-trace.csv;${PRELOAD_VAR}"
                TIMEOUT 30
                PASS_REGULAR_EXPRESSION "signal_bad_cookie_ok.*contamination_seen=1.*detach_blocked=1")

        add_test(NAME test_detach_hotloop_signal_pthread_create_gate_strict
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                    --pthread-gate-race-check
                    --threads 4
                    --creator-threads 4)
        set_tests_properties(test_detach_hotloop_signal_pthread_create_gate_strict
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_detach_hot_target;PEAK_MAX_NUM_THREADS=128;PEAK_ENABLE_PER_TARGET_HEARTBEAT=0;PEAK_ENABLE_GLOBAL_HEARTBEAT=0;PEAK_ENABLE_REATTACH=0;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;PEAK_HIBERNATION_CYCLE=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_HELPER=/no/such/peak_detach_helper;PEAK_TEST_ENABLE_STRICT_GATE_DELAY=1;PEAK_TEST_STRICT_GATE_DELAY_US=250000;PEAK_DETACH_TRACE_PATH=${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-signal-pthread-create-gate-trace.csv;${PRELOAD_VAR}"
                TIMEOUT 60
                PASS_REGULAR_EXPRESSION "pthread_gate_race_ok.*gate_waiters_ok=1.*create_attempted_during_gate=4.*child_started_while_gate=0")

        add_test(NAME test_detach_hotloop_batch_strict
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_hotloop_trace_check.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --threads 4
                    --seconds 2
                    --samples 1
                    --timeout 30
                    --paired-targets
                    --disable-reattach
                    --peak-cost 0
                    --trace-prefix ${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-batch-trace
                    --require-trace-diagnostics
                    --require-detach-source per-target-heartbeat
                    --min-detach-request-calls 1
                    --require-detach-batch-size 2
                    --fail-on-transition-skips)
        set_tests_properties(test_detach_hotloop_batch_strict
            PROPERTIES
                TIMEOUT 45
                PASS_REGULAR_EXPRESSION "hotloop_trace_check_ok")
        add_test(NAME test_detach_hotloop_global_source_strict
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_hotloop_trace_check.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --threads 4
                    --seconds 3
                    --samples 1
                    --timeout 45
                    --disable-reattach
                    --disable-per-target-heartbeat
                    --enable-global-heartbeat
                    --peak-cost 0
                    --global-overhead-ratio 0.000001
                    --trace-prefix ${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-global-source-trace
                    --require-trace-diagnostics
                    --require-detach-source global-heartbeat
                    --min-detach-request-calls 1
                    --fail-on-transition-skips)
        set_tests_properties(test_detach_hotloop_global_source_strict
            PROPERTIES
                TIMEOUT 45
                PASS_REGULAR_EXPRESSION "hotloop_trace_check_ok")
        add_test(NAME test_detach_hotloop_global_ignores_cold_one_shot_strict
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_hotloop_trace_check.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --threads 4
                    --seconds 2
                    --samples 1
                    --timeout 30
                    --disable-reattach
                    --disable-per-target-heartbeat
                    --enable-global-heartbeat
                    --cold-one-shot-target
                    --peak-cost 0
                    --overhead-ratio 0.005
                    --global-overhead-ratio 0.000001
                    --trace-prefix ${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-global-cold-trace
                    --require-trace-diagnostics
                    --require-detach-source global-heartbeat
                    --min-detach-request-calls 1
                    --fail-on-transition-skips)
        set_tests_properties(test_detach_hotloop_global_ignores_cold_one_shot_strict
            PROPERTIES
                TIMEOUT 60
                PASS_REGULAR_EXPRESSION "hotloop_trace_check_ok")
        add_test(NAME test_detach_hotloop_cold_one_shot_policy_strict
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_hotloop_trace_check.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --threads 4
                    --seconds 2
                    --samples 1
                    --timeout 30
                    --enable-global-heartbeat
                    --cold-one-shot-target
                    --peak-cost 0
                    --overhead-ratio 0.005
                    --global-overhead-ratio 0.000001
                    --trace-prefix ${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-cold-policy-trace
                    --require-trace-diagnostics
                    --fail-on-transition-skips)
        set_tests_properties(test_detach_hotloop_cold_one_shot_policy_strict
            PROPERTIES
                TIMEOUT 45
                PASS_REGULAR_EXPRESSION "hotloop_trace_check_ok")
        if(TARGET test_detach_fake_helper)
            add_test(NAME test_detach_hotloop_batch_retry_preserves_pending_strict
                COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                        --controller-batch-retry-check)
            set_tests_properties(test_detach_hotloop_batch_retry_preserves_pending_strict
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_detach_hot_target,peak_detach_hot_target_two;PEAK_MAX_NUM_THREADS=16;PEAK_ENABLE_PER_TARGET_HEARTBEAT=0;PEAK_ENABLE_GLOBAL_HEARTBEAT=0;PEAK_ENABLE_REATTACH=0;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;PEAK_HIBERNATION_CYCLE=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=synthetic-stop-file-once;FAKE_DETACH_HELPER_STOP_PC_FILE=${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-batch-retry-pc.txt;PEAK_DETACH_TRACE_PATH=${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-batch-retry-trace.csv;${PRELOAD_VAR}"
                    PASS_REGULAR_EXPRESSION "controller_batch_retry_ok"
                    TIMEOUT 30)
            # Request 0 may be consumed before request 1 is queued.  Validate
            # each target's exact strict lifecycle without asserting same-batch
            # timing, which is not a controller state-machine contract.
            add_test(NAME test_detach_hotloop_two_target_lifecycle_strict
                COMMAND ${Python3_EXECUTABLE}
                        ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_hotloop_trace_check.py
                        --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                        --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                        --controller-two-target-lifecycle-check
                        --trace-path ${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-two-target-lifecycle-trace.csv
                        --detach-helper $<TARGET_FILE:test_detach_fake_helper>
                        --timeout 15)
            set_tests_properties(test_detach_hotloop_two_target_lifecycle_strict
                PROPERTIES
                    PASS_REGULAR_EXPRESSION "controller_two_target_lifecycle_trace_ok"
                    TIMEOUT 30)
            add_test(NAME test_detach_hotloop_two_target_lifecycle_unsafe_shutdown_rejected
                COMMAND ${Python3_EXECUTABLE}
                        ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_hotloop_trace_check.py
                        --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                        --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                        --controller-two-target-lifecycle-check
                        --controller-helper-scenario shutdown-missing-response
                        --trace-path ${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-two-target-lifecycle-unsafe-shutdown-trace.csv
                        --detach-helper $<TARGET_FILE:test_detach_fake_helper>
                        --timeout 15)
            set_tests_properties(test_detach_hotloop_two_target_lifecycle_unsafe_shutdown_rejected
                PROPERTIES
                    PASS_REGULAR_EXPRESSION "controller_two_target_lifecycle_unsafe_shutdown_rejected_ok"
                    TIMEOUT 30)
            add_test(NAME test_detach_hotloop_no_trace_pending_age_strict
                COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                        --controller-no-trace-pending-age-check)
            set_tests_properties(test_detach_hotloop_no_trace_pending_age_strict
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_detach_hot_target;PEAK_MAX_NUM_THREADS=16;PEAK_ENABLE_PER_TARGET_HEARTBEAT=0;PEAK_ENABLE_GLOBAL_HEARTBEAT=0;PEAK_ENABLE_REATTACH=0;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;PEAK_HIBERNATION_CYCLE=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=success-zero;PEAK_CONTROLLER_MAX_PENDING_AGE_MS=20;PEAK_CONTROLLER_MAX_RETRY_COUNT=0;${PRELOAD_VAR}"
                    PASS_REGULAR_EXPRESSION "controller_no_trace_pending_age_ok"
                    TIMEOUT 30)
            add_test(NAME test_detach_helper_warmup_strict
                COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                        --helper-warmup-check)
            set_tests_properties(test_detach_helper_warmup_strict
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_detach_hot_target;PEAK_MAX_NUM_THREADS=16;PEAK_ENABLE_PER_TARGET_HEARTBEAT=0;PEAK_ENABLE_GLOBAL_HEARTBEAT=0;PEAK_ENABLE_REATTACH=0;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;PEAK_HIBERNATION_CYCLE=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=auto;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=success-zero;FAKE_DETACH_HELPER_LOG=${PROJECT_BINARY_DIR}/test/detach_runtime/peak-helper-warmup.log;FAKE_DETACH_HELPER_TRUNCATE_LOG_ON_START=1;${PRELOAD_VAR}"
                    PASS_REGULAR_EXPRESSION "helper_warmup_ok"
                    TIMEOUT 30)
            add_test(NAME test_detach_helper_warmup_failure_latch_strict
                COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                        --helper-warmup-failure-latch-check)
            set_tests_properties(test_detach_helper_warmup_failure_latch_strict
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_detach_hot_target;PEAK_MAX_NUM_THREADS=16;PEAK_ENABLE_PER_TARGET_HEARTBEAT=0;PEAK_ENABLE_GLOBAL_HEARTBEAT=0;PEAK_ENABLE_REATTACH=0;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;PEAK_HIBERNATION_CYCLE=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=auto;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=handshake-fail;FAKE_DETACH_HELPER_LOG=${PROJECT_BINARY_DIR}/test/detach_runtime/peak-helper-warmup-failure.log;${PRELOAD_VAR}"
                    PASS_REGULAR_EXPRESSION "helper_warmup_failure_latch_ok"
                    TIMEOUT 30)
            add_test(NAME test_detach_hotloop_reattach_entry_byte_gum_pc_strict
                COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                        --controller-reattach-retry-check)
            set_tests_properties(test_detach_hotloop_reattach_entry_byte_gum_pc_strict
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_detach_hot_target;PEAK_MAX_NUM_THREADS=16;PEAK_ENABLE_PER_TARGET_HEARTBEAT=0;PEAK_ENABLE_GLOBAL_HEARTBEAT=0;PEAK_ENABLE_REATTACH=0;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;PEAK_HIBERNATION_CYCLE=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=synthetic-stop-file-once;FAKE_DETACH_HELPER_STOP_PC_FILE=${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-reattach-retry-pc.txt;FAKE_DETACH_HELPER_LOG=${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-reattach-retry-helper.log;PEAK_DETACH_TRACE_PATH=${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-reattach-retry-trace.csv;${PRELOAD_VAR}"
                    PASS_REGULAR_EXPRESSION "controller_reattach_entry_bytes_ok"
                    SKIP_RETURN_CODE 77
                    TIMEOUT 30)
            foreach(_reattach_gum_pc_case IN ITEMS on-enter-plus-one on-leave on-invoke enter-thunk)
                add_test(NAME test_detach_hotloop_reattach_entry_byte_gum_pc_${_reattach_gum_pc_case}_strict
                    COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                            --controller-reattach-retry-check
                            --unsupported-gum-pc-case ${_reattach_gum_pc_case})
                set_tests_properties(test_detach_hotloop_reattach_entry_byte_gum_pc_${_reattach_gum_pc_case}_strict
                    PROPERTIES
                        ENVIRONMENT "PEAK_TARGET=peak_detach_hot_target;PEAK_MAX_NUM_THREADS=16;PEAK_ENABLE_PER_TARGET_HEARTBEAT=0;PEAK_ENABLE_GLOBAL_HEARTBEAT=0;PEAK_ENABLE_REATTACH=0;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;PEAK_HIBERNATION_CYCLE=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=synthetic-stop-file-once;FAKE_DETACH_HELPER_STOP_PC_FILE=${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-reattach-retry-${_reattach_gum_pc_case}-pc.txt;FAKE_DETACH_HELPER_LOG=${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-reattach-retry-${_reattach_gum_pc_case}-helper.log;PEAK_DETACH_TRACE_PATH=${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-reattach-retry-${_reattach_gum_pc_case}-trace.csv;${PRELOAD_VAR}"
                        PASS_REGULAR_EXPRESSION "controller_reattach_entry_bytes_ok"
                        SKIP_RETURN_CODE 77
                        TIMEOUT 30)
            endforeach()
            foreach(_unsupported_gum_pc_case IN ITEMS on-enter-plus-one on-leave on-invoke enter-thunk)
                add_test(NAME test_detach_hotloop_entry_byte_gum_pc_${_unsupported_gum_pc_case}_strict
                    COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                            --controller-unsupported-gum-pc-retry-check
                            --unsupported-gum-pc-case ${_unsupported_gum_pc_case})
                set_tests_properties(test_detach_hotloop_entry_byte_gum_pc_${_unsupported_gum_pc_case}_strict
                    PROPERTIES
                        ENVIRONMENT "PEAK_TARGET=peak_detach_hot_target,peak_detach_hot_target_two;PEAK_MAX_NUM_THREADS=16;PEAK_ENABLE_PER_TARGET_HEARTBEAT=0;PEAK_ENABLE_GLOBAL_HEARTBEAT=0;PEAK_ENABLE_REATTACH=0;PEAK_COST=0;PEAK_HEARTBEAT_INTERVAL=0;PEAK_HIBERNATION_CYCLE=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=synthetic-stop-file-once;FAKE_DETACH_HELPER_STOP_PC_FILE=${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-unsupported-gum-pc-${_unsupported_gum_pc_case}.txt;FAKE_DETACH_HELPER_LOG=${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-unsupported-gum-pc-${_unsupported_gum_pc_case}-helper.log;PEAK_DETACH_TRACE_PATH=${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-unsupported-gum-pc-${_unsupported_gum_pc_case}-trace.csv;${PRELOAD_VAR}"
                        PASS_REGULAR_EXPRESSION "controller_unsupported_gum_pc_entry_bytes_ok"
                        SKIP_RETURN_CODE 77
                        TIMEOUT 30)
            endforeach()
        endif()
        add_test(NAME test_detach_hotloop_batch_detach_strict
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_hotloop_trace_check.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --threads 4
                    --seconds 3
                    --samples 1
                    --timeout 45
                    --paired-targets
                    --peak-cost 0
                    --overhead-ratio 0.000001
                    --enable-global-heartbeat
                    --global-overhead-ratio 2.00
                    --trace-prefix ${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-batch-detach-trace
                    --require-detach-batch-size 2)
        set_tests_properties(test_detach_hotloop_batch_detach_strict
            PROPERTIES
                TIMEOUT 60
                PASS_REGULAR_EXPRESSION "hotloop_trace_check_ok")
        add_test(NAME test_detach_hotloop_lifecycle_parser
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_hotloop_trace_check.py
                    --self-test-lifecycle-parser)
        set_tests_properties(test_detach_hotloop_lifecycle_parser
            PROPERTIES
                PASS_REGULAR_EXPRESSION "detach_hotloop_lifecycle_parser_ok")
        add_test(NAME test_detach_hotloop_controller_output_contract
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_hotloop_trace_check.py
                    --self-test-controller-output-contract)
        set_tests_properties(test_detach_hotloop_controller_output_contract
            PROPERTIES
                PASS_REGULAR_EXPRESSION "detach_hotloop_controller_output_contract_ok")
        add_test(NAME test_detach_hotloop_reattach_cooldown_strict
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_hotloop_trace_check.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --threads 4
                    --seconds 2
                    --samples 1
                    --timeout 45
                    --overhead-ratio 0.01
                    --trace-prefix ${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-reattach-cooldown-trace
                    --require-trace-diagnostics
                    --reattach-cooldown-ms 60000
                    --max-reattach-success 0
                    --fail-on-transition-skips)
        set_tests_properties(test_detach_hotloop_reattach_cooldown_strict
            PROPERTIES
                TIMEOUT 60
                PASS_REGULAR_EXPRESSION "hotloop_trace_check_ok")
        foreach(_short_reattach_case IN ITEMS implicit explicit_50 disabled unfunded)
            set(_short_reattach_cycle)
            set(_short_reattach_expect)
            set(_short_reattach_ratio 0.10)
            if(_short_reattach_case STREQUAL "explicit_50")
                set(_short_reattach_cycle PEAK_HIBERNATION_CYCLE=50)
            elseif(_short_reattach_case STREQUAL "disabled")
                set(_short_reattach_cycle PEAK_HIBERNATION_CYCLE=0)
            elseif(_short_reattach_case STREQUAL "unfunded")
                set(_short_reattach_ratio 0.0001)
            endif()
            if(NOT _short_reattach_case STREQUAL "implicit")
                set(_short_reattach_expect --expect-no-reattach)
            endif()
            add_test(NAME test_detach_hotloop_short_reattach_${_short_reattach_case}
                COMMAND ${CMAKE_COMMAND} -E env --unset=PEAK_HIBERNATION_CYCLE
                    ${_short_reattach_cycle} "${PRELOAD_VAR}" $<TARGET_FILE:test_detach_hotloop>
                    --short-reattach-check ${_short_reattach_expect})
            set_tests_properties(test_detach_hotloop_short_reattach_${_short_reattach_case}
                PROPERTIES
                    TIMEOUT 10
                    ENVIRONMENT "PEAK_TARGET=peak_detach_hot_target;PEAK_ENABLE_PER_TARGET_HEARTBEAT=0;PEAK_ENABLE_GLOBAL_HEARTBEAT=1;PEAK_ENABLE_REATTACH=1;PEAK_REATTACH_COOLDOWN_MS=400;PEAK_HEARTBEAT_INTERVAL=0.1;PEAK_HB_MIN_US=100000;PEAK_HB_MAX_US=100000;PEAK_COST=0.001;PEAK_GLOBAL_OVERHEAD_RATIO=${_short_reattach_ratio};PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=strict")
        endforeach()
        add_test(NAME test_detach_hotloop_observed_overhead_reattach_guard_strict
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_hotloop_trace_check.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --threads 4
                    --seconds 2
                    --samples 1
                    --timeout 45
                    --overhead-ratio 0.01
                    --global-overhead-ratio 0.000001
                    --trace-prefix ${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-observed-overhead-guard-trace
                    --require-trace-diagnostics
                    --reattach-cooldown-ms 0
                    --max-reattach-success 0
                    --require-observed-guard-suppression
                    --fail-on-transition-skips)
        set_tests_properties(test_detach_hotloop_observed_overhead_reattach_guard_strict
            PROPERTIES
                TIMEOUT 60
                PASS_REGULAR_EXPRESSION "hotloop_trace_check_ok")
        # Hosted runners can perturb these short baselines substantially. Keep
        # this smoke test structural; Frontera same-node B-A-B owns performance.
        add_test(NAME test_detach_milc_like_timed_window_scheduler
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_milc_like
                    --timed-window-scheduler-self-test)
        add_test(NAME test_detach_milc_like_ab_strict
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_milc_like_ab_check.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_milc_like
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --work-dir ${PROJECT_BINARY_DIR}/test/detach_runtime/milc-like-ab-strict
                    --threads 4
                    --seconds 6
                    --iterations 0
                    --inner-work 8
                    --phase-repeats 8192
                    --warmup-windows 0
                    --warmup-checkpoints 0
                    --timeout 90
                    --target-overhead-ratio 0.000001
                    --global-overhead-ratio 0.00001
                    --max-overhead-ratio 2.0
                    --min-overhead-ratio -1.0
                    --min-max-accounting-ratio 0.0
                    --max-stable-accounting-ratio 20.0
                    --max-final-accounting-ratio 20.0
                    --max-final-profile-denominator-error 20.0
                    --max-reported-profile-control-denominator-error 0.01
                    --max-baseline-drift -1.0
                    --min-weighted-call-coverage 0.0
                    --min-phase-target-breadth 0.0
                    --min-detach-success 20
                    --min-reattach-success 0
                    --min-distinct-detach 32
                    --min-distinct-reattach 0)
        set_tests_properties(test_detach_milc_like_ab_strict
            PROPERTIES
                TIMEOUT 110
                LABELS "smoke"
                PASS_REGULAR_EXPRESSION "milc_like_ab_check_ok")
        add_test(NAME test_detach_milc_like_ab_signal
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_milc_like_ab_check.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_milc_like
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --work-dir ${PROJECT_BINARY_DIR}/test/detach_runtime/milc-like-ab-signal
                    --threads 4
                    --seconds 6
                    --iterations 0
                    --inner-work 8
                    --phase-repeats 8192
                    --warmup-windows 0
                    --warmup-checkpoints 0
                    --timeout 90
                    --detach-backend signal
                    --target-overhead-ratio 0.000001
                    --global-overhead-ratio 0.00001
                    --max-overhead-ratio 2.0
                    --min-overhead-ratio -1.0
                    --min-max-accounting-ratio 0.0
                    --max-stable-accounting-ratio 20.0
                    --max-final-accounting-ratio 20.0
                    --max-final-profile-denominator-error 20.0
                    --max-reported-profile-control-denominator-error 0.01
                    --max-baseline-drift -1.0
                    --min-weighted-call-coverage 0.0
                    --min-phase-target-breadth 0.0
                    --min-detach-success 20
                    --min-reattach-success 0
                    --min-distinct-detach 32
                    --min-distinct-reattach 0)
        set_tests_properties(test_detach_milc_like_ab_signal
            PROPERTIES
                TIMEOUT 110
                LABELS "smoke"
                PASS_REGULAR_EXPRESSION "milc_like_ab_check_ok")
        # Fixed-topology acceptance needs 14 CPUs and stable performance.
        # Keep these tests intact but out of generic hosted CI via the
        # stress label.  A lower observed overhead is a success, so coverage
        # is guarded explicitly instead of imposing a minimum slowdown.
        add_test(NAME test_detach_milc_like_acceptance_strict_long
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_milc_like_ab_check.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_milc_like
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --work-dir ${PROJECT_BINARY_DIR}/test/detach_runtime/milc-like-acceptance-strict-long
                    --threads 13
                    --seconds 60
                    --iterations 2000
                    --inner-work 128
                    --phase-repeats 1024
                    --checkpoint-calls 20000000
                    --pin-workers
                    --affinity-cpus 14
                    --window-ms 1000
                    --warmup-windows 0
                    --warmup-checkpoints 5
                    --min-progress-intervals 20
                    --timeout 300
                    --target-overhead-ratio 0.005
                    --global-overhead-ratio 0.05
                    --max-overhead-ratio 0.06
                    --min-overhead-ratio -1.0
                    --min-max-accounting-ratio 0.0
                    --max-stable-accounting-ratio 0.06
                    --max-final-accounting-ratio 0.06
                    --max-final-profile-denominator-error 0.01
                    --max-reported-profile-control-denominator-error 0.01
                    --max-baseline-drift 0.05
                    --min-weighted-call-coverage 0.001
                    --min-phase-target-breadth 1.0
                    --min-final-detached-targets 832
                    --min-final-reattached-targets 832
                    --min-final-revisited-targets 832
                    --disable-trace)
        set_tests_properties(test_detach_milc_like_acceptance_strict_long
            PROPERTIES
                TIMEOUT 330
                LABELS "long;acceptance;stress"
                PASS_REGULAR_EXPRESSION "milc_like_ab_check_ok")
        add_test(NAME test_detach_milc_like_acceptance_signal_long
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_milc_like_ab_check.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_milc_like
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --work-dir ${PROJECT_BINARY_DIR}/test/detach_runtime/milc-like-acceptance-signal-long
                    --threads 13
                    --seconds 60
                    --iterations 2000
                    --inner-work 128
                    --phase-repeats 1024
                    --checkpoint-calls 20000000
                    --pin-workers
                    --affinity-cpus 14
                    --window-ms 1000
                    --warmup-windows 0
                    --warmup-checkpoints 5
                    --min-progress-intervals 20
                    --timeout 300
                    --detach-backend signal
                    --target-overhead-ratio 0.005
                    --global-overhead-ratio 0.05
                    --max-overhead-ratio 0.06
                    --min-overhead-ratio -1.0
                    --min-max-accounting-ratio 0.0
                    --max-stable-accounting-ratio 0.06
                    --max-final-accounting-ratio 0.06
                    --max-final-profile-denominator-error 0.01
                    --max-reported-profile-control-denominator-error 0.01
                    --max-baseline-drift 0.05
                    --min-weighted-call-coverage 0.001
                    --min-phase-target-breadth 1.0
                    --min-final-detached-targets 832
                    --min-final-reattached-targets 832
                    --min-final-revisited-targets 832
                    --disable-trace)
        set_tests_properties(test_detach_milc_like_acceptance_signal_long
            PROPERTIES
                TIMEOUT 330
                LABELS "long;acceptance;stress"
                PASS_REGULAR_EXPRESSION "milc_like_ab_check_ok")
        add_test(NAME test_detach_milc_like_coverage_revisit_strict_long
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_milc_like_ab_check.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_milc_like
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --work-dir ${PROJECT_BINARY_DIR}/test/detach_runtime/milc-like-coverage-revisit-strict-long
                    --threads 13
                    --seconds 60
                    --iterations 2000
                    --inner-work 128
                    --phase-repeats 1024
                    --checkpoint-calls 20000000
                    --pin-workers
                    --affinity-cpus 14
                    --window-ms 1000
                    --warmup-windows 0
                    --warmup-checkpoints 5
                    --min-progress-intervals 20
                    --timeout 360
                    --target-overhead-ratio 0.005
                    --global-overhead-ratio 0.05
                    --reattach-cooldown-ms 10000
                    --max-overhead-ratio 2.0
                    --min-overhead-ratio -1.0
                    --min-max-accounting-ratio 0.0
                    --max-stable-accounting-ratio 2.0
                    --max-final-accounting-ratio 2.0
                    --max-final-profile-denominator-error 0.01
                    --max-reported-profile-control-denominator-error 0.01
                    --max-baseline-drift 0.10
                    --min-weighted-call-coverage 0.00005
                    --min-phase-target-breadth 0.0
                    --min-detach-success 100
                    --min-reattach-success 84
                    --min-distinct-detach 832
                    --min-distinct-reattach 84
                    --min-revisit-profile-growth 84
                    --min-revisit-target-breadth 0.10
                    --max-reattached-without-growth 8
                    --require-reattach)
        set_tests_properties(test_detach_milc_like_coverage_revisit_strict_long
            PROPERTIES
                TIMEOUT 390
                LABELS "long;coverage;stress"
                PASS_REGULAR_EXPRESSION "milc_like_ab_check_ok")
        add_test(NAME test_detach_milc_like_synthetic_policy_diagnostics
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_milc_like_ab_check.py
                    --synthetic-policy-diagnostics)
        set_tests_properties(test_detach_milc_like_synthetic_policy_diagnostics
            PROPERTIES
                TIMEOUT 10
                PASS_REGULAR_EXPRESSION "milc_like_synthetic_policy_diagnostics_ok")
        foreach(_milc_backend IN ITEMS auto signal)
            if(_milc_backend STREQUAL "auto")
                set(_milc_backend_args --detach-backend auto)
            elseif(_milc_backend STREQUAL "signal")
                set(_milc_backend_args --detach-backend signal)
            endif()
            foreach(_milc_sample RANGE 1 3)
                add_test(NAME test_detach_milc_like_untraced_${_milc_backend}_stress_${_milc_sample}
                    COMMAND ${Python3_EXECUTABLE}
                            ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_milc_like_ab_check.py
                            --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_milc_like
                            --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                            --work-dir ${PROJECT_BINARY_DIR}/test/detach_runtime/milc-like-untraced-${_milc_backend}-${_milc_sample}
                            --threads 13
                            --seconds 20
                            --iterations 0
                            --inner-work 8
                            --phase-repeats 8192
                            --pin-workers
                            --affinity-cpus 14
                            --warmup-windows 0
                            --warmup-checkpoints 0
                            --timeout 120
                            ${_milc_backend_args}
                            --target-overhead-ratio 0.005
                            --global-overhead-ratio 0.05
                            --max-overhead-ratio 2.0
                            --min-overhead-ratio -1.0
                            --max-final-accounting-ratio 20.0
                            --max-final-profile-denominator-error 20.0
                            --max-baseline-drift 0.35
                            --min-weighted-call-coverage 0.0
                            --min-phase-target-breadth 0.0
                            --min-final-detached-targets 1
                            --min-final-reattached-targets 1
                            --disable-trace)
                set_tests_properties(test_detach_milc_like_untraced_${_milc_backend}_stress_${_milc_sample}
                    PROPERTIES
                        TIMEOUT 135
                        LABELS "long;stress"
                        PASS_REGULAR_EXPRESSION "milc_like_ab_check_ok")
            endforeach()
        endforeach()
        # Saturate all 832 hook lifecycles. This transition fixture keeps every
        # lifecycle/accounting gate but does not reject hosted runs for an
        # unstable unprofiled B-A-B baseline; dedicated stress and Frontera
        # same-node B-A-B tests own performance validation.
        add_test(NAME test_detach_milc_like_reattach_redetach_strict
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_milc_like_ab_check.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_milc_like
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --work-dir ${PROJECT_BINARY_DIR}/test/detach_runtime/milc-like-reattach-redetach-strict
                    --threads 4
                    --seconds 6
                    --iterations 0
                    --inner-work 8
                    --phase-repeats 1024
                    --warmup-windows 0
                    --warmup-checkpoints 0
                    --timeout 90
                    --target-overhead-ratio 0.00000001
                    --global-overhead-ratio 10.0
                    --global-reattach-factor 100.0
                    --max-overhead-ratio 50.0
                    --min-overhead-ratio -1.0
                    --max-stable-accounting-ratio 20.0
                    --max-final-accounting-ratio 20.0
                    --max-final-profile-denominator-error 20.0
                    --max-reported-profile-control-denominator-error 0.01
                    --max-baseline-drift -1.0
                    --min-weighted-call-coverage 0.0
                    --min-phase-target-breadth 1.0
                    --min-detach-success 100
                    --min-reattach-success 100
                    --min-distinct-detach 832
                    --min-distinct-reattach 832
                    --min-redetach-after-reattach 832
                    --min-revisit-profile-growth 0
                    --require-reattach)
        set_tests_properties(test_detach_milc_like_reattach_redetach_strict
            PROPERTIES
                TIMEOUT 110
                PASS_REGULAR_EXPRESSION "milc_like_ab_check_ok")
        add_test(NAME test_detach_milc_like_reattach_redetach_signal
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_milc_like_ab_check.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_milc_like
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --work-dir ${PROJECT_BINARY_DIR}/test/detach_runtime/milc-like-reattach-redetach-signal
                    --threads 4
                    --seconds 6
                    --iterations 0
                    --inner-work 8
                    --phase-repeats 1024
                    --warmup-windows 0
                    --warmup-checkpoints 0
                    --timeout 90
                    --detach-backend signal
                    --target-overhead-ratio 0.00000001
                    --global-overhead-ratio 10.0
                    --global-reattach-factor 100.0
                    --max-overhead-ratio 50.0
                    --min-overhead-ratio -1.0
                    --max-stable-accounting-ratio 20.0
                    --max-final-accounting-ratio 20.0
                    --max-final-profile-denominator-error 20.0
                    --max-reported-profile-control-denominator-error 0.01
                    --max-baseline-drift -1.0
                    --min-weighted-call-coverage 0.0
                    --min-phase-target-breadth 1.0
                    --min-detach-success 100
                    --min-reattach-success 100
                    --min-distinct-detach 832
                    --min-distinct-reattach 832
                    --min-redetach-after-reattach 832
                    --min-revisit-profile-growth 0
                    --require-reattach)
        set_tests_properties(test_detach_milc_like_reattach_redetach_signal
            PROPERTIES
                TIMEOUT 110
                PASS_REGULAR_EXPRESSION "milc_like_ab_check_ok")
        add_test(NAME test_detach_hotloop_signal_reattach_trace_strict
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_hotloop_trace_check.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --threads 4
                    --seconds 2
                    --samples 1
                    --timeout 60
                    --overhead-ratio 0.05
                    --global-overhead-ratio 0.10
                    --trace-prefix ${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-signal-reattach-trace
                    --require-reattach
                    --require-trace-diagnostics
                    --detach-backend signal
                    --fail-on-transition-skips
                    --max-reattach-classify-failed 0)
        set_tests_properties(test_detach_hotloop_signal_reattach_trace_strict
            PROPERTIES
                TIMEOUT 75
                PASS_REGULAR_EXPRESSION "hotloop_trace_check_ok"
                SKIP_RETURN_CODE 77)
        # Transient-thread churn tests validate lifecycle safety, so their
        # policy ratio allows the faster pre-detach sampler to reach reattach.
        # Steady-state cost remains gated by callback_hotpath_matrix.
        add_test(NAME test_detach_hotloop_signal_thread_spawn_reattach_trace_strict
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_hotloop_trace_check.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --threads 8
                    --seconds 5
                    --samples 2
                    --timeout 180
                    --overhead-ratio 0.10
                    --global-overhead-ratio 0.10
                    --trace-prefix ${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-signal-spawn-reattach-trace
                    --require-reattach
                    --require-trace-diagnostics
                    --detach-backend signal
                    --spawn-transient-threads
                    --spawner-threads 4
                    --peak-max-threads 256
                    --thread-slack 128
                    --fail-on-transition-skips
                    --max-detach-classify-failed 1
                    --max-reattach-classify-failed 0)
        set_tests_properties(test_detach_hotloop_signal_thread_spawn_reattach_trace_strict
            PROPERTIES
                TIMEOUT 210
                PASS_REGULAR_EXPRESSION "hotloop_trace_check_ok"
                SKIP_RETURN_CODE 77)
        add_test(NAME test_detach_hotloop_helper_thread_spawn_reattach_trace_strict
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_hotloop_trace_check.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --threads 8
                    --seconds 5
                    --samples 2
                    --timeout 180
                    --overhead-ratio 0.10
                    --global-overhead-ratio 0.10
                    --trace-prefix ${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-helper-spawn-reattach-trace
                    --require-reattach
                    --require-trace-diagnostics
                    --detach-backend helper
                    --detach-helper $<TARGET_FILE:test_peak_detach_helper>
                    --helper-retry-log-prefix ${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-helper-spawn-reattach-retry
                    --spawn-transient-threads
                    --spawner-threads 4
                    --peak-max-threads 256
                    --thread-slack 128
                    --fail-on-transition-skips
                    --max-reattach-classify-failed 0
                    --skip-helper-unavailable)
        set_tests_properties(test_detach_hotloop_helper_thread_spawn_reattach_trace_strict
            PROPERTIES
                TIMEOUT 210
                PASS_REGULAR_EXPRESSION "hotloop_trace_check_ok"
                SKIP_RETURN_CODE 77)
        add_test(NAME test_detach_hotloop_helper_sigchld_ignored_reattach_trace_strict
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_hotloop_trace_check.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_hotloop
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --threads 4
                    --seconds 3
                    --samples 1
                    --timeout 60
                    --overhead-ratio 0.10
                    --global-overhead-ratio 0.10
                    --trace-prefix ${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-helper-sigchld-ignored-reattach-trace
                    --require-reattach
                    --require-trace-diagnostics
                    --detach-backend helper
                    --detach-helper $<TARGET_FILE:test_detach_helper_sigchld_ignored_wrapper>
                    --helper-retry-log-prefix ${PROJECT_BINARY_DIR}/test/detach_runtime/peak-hotloop-helper-sigchld-ignored-reattach-retry
                    --fail-on-transition-skips
                    --max-reattach-classify-failed 0
                    --skip-helper-unavailable)
        set_tests_properties(test_detach_hotloop_helper_sigchld_ignored_reattach_trace_strict
            PROPERTIES
                ENVIRONMENT "TEST_REAL_DETACH_HELPER=$<TARGET_FILE:test_peak_detach_helper>"
                TIMEOUT 75
                PASS_REGULAR_EXPRESSION "hotloop_trace_check_ok"
                SKIP_RETURN_CODE 77)
        add_test(NAME test_detach_stale_threads_strict
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_stale_threads
                    --active-threads 8
                    --stale-threads 24
                    --stale-calls 2048
                    --active-after-stale
                    --seconds 2)
        set_tests_properties(test_detach_stale_threads_strict
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_detach_stale_target;PEAK_MAX_NUM_THREADS=96;PEAK_ENABLE_PER_TARGET_HEARTBEAT=1;PEAK_ENABLE_REATTACH=0;PEAK_OVERHEAD_RATIO=0.000001;PEAK_HEARTBEAT_INTERVAL=0.001;PEAK_HIBERNATION_CYCLE=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=strict;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "peak_detach_stale_target[*][*]*\\|[ \t]+[1-9][0-9]*\\|"
                FAIL_REGULAR_EXPRESSION "not proven safe|leaving listener state alive|fatal|tracked thread snapshot exceeded|thread id .* exceeds|detach helper shutdown failed|timed out draining pending target hook detach/reattach requests"
                TIMEOUT 40)
        add_test(NAME test_detach_stale_threads_signal_strict
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_stale_threads
                    --active-threads 8
                    --stale-threads 24
                    --stale-calls 2048
                    --active-after-stale
                    --seconds 2)
        set_tests_properties(test_detach_stale_threads_signal_strict
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_detach_stale_target;PEAK_MAX_NUM_THREADS=128;PEAK_ENABLE_PER_TARGET_HEARTBEAT=1;PEAK_ENABLE_REATTACH=0;PEAK_OVERHEAD_RATIO=0.000001;PEAK_HEARTBEAT_INTERVAL=0.001;PEAK_HIBERNATION_CYCLE=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_HELPER=/no/such/peak_detach_helper;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "peak_detach_stale_target[*][*]*\\|[ \t]+[1-9][0-9]*\\|"
                FAIL_REGULAR_EXPRESSION "not proven safe|leaving listener state alive|fatal|tracked thread snapshot exceeded|thread id .* exceeds|detach helper shutdown failed|timed out draining pending target hook detach/reattach requests|Gum [^\\r\\n]* failed"
                TIMEOUT 45)

        add_test(NAME test_detach_stale_threads_signal_unrelated_spin_strict
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_stale_threads
                    --active-threads 8
                    --stale-threads 16
                    --stale-calls 2048
                    --active-after-stale
                    --seconds 2
                    --stale-mode unrelated-spin)
        set_tests_properties(test_detach_stale_threads_signal_unrelated_spin_strict
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_detach_stale_target;PEAK_MAX_NUM_THREADS=128;PEAK_ENABLE_PER_TARGET_HEARTBEAT=1;PEAK_ENABLE_REATTACH=0;PEAK_OVERHEAD_RATIO=0.000001;PEAK_HEARTBEAT_INTERVAL=0.001;PEAK_HIBERNATION_CYCLE=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_HELPER=/no/such/peak_detach_helper;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "stale_mode=unrelated-spin.*stale_blocked=16.*stale_calls=32768.*unrelated_effect=[1-9][0-9]*"
                FAIL_REGULAR_EXPRESSION "not proven safe|leaving listener state alive|fatal|tracked thread snapshot exceeded|thread id .* exceeds|detach helper shutdown failed|timed out draining pending target hook detach/reattach requests|Gum [^\\r\\n]* failed"
                TIMEOUT 45)

        add_test(NAME test_detach_stale_threads_strict_low_tracking_capacity
            COMMAND ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_stale_threads
                    --active-threads 8
                    --stale-threads 24
                    --stale-calls 2048
                    --active-after-stale
                    --seconds 2)
        set_tests_properties(test_detach_stale_threads_strict_low_tracking_capacity
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_detach_stale_target;PEAK_MAX_NUM_THREADS=8;PEAK_ENABLE_PER_TARGET_HEARTBEAT=1;PEAK_ENABLE_REATTACH=0;PEAK_OVERHEAD_RATIO=0.000001;PEAK_HEARTBEAT_INTERVAL=0.001;PEAK_HIBERNATION_CYCLE=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=strict;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "peak_detach_stale_target[*][*]*\\|[ \t]+[1-9][0-9]*\\|"
                FAIL_REGULAR_EXPRESSION "not proven safe|leaving listener state alive|fatal|tracked thread snapshot exceeded|thread id .* exceeds|detach helper shutdown failed|timed out draining pending target hook detach/reattach requests"
                TIMEOUT 40)
        add_test(NAME test_detach_stale_threads_reattach_strict
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/detach_runtime/run_detach_stale_threads_trace_check.py
                    --exe ${PROJECT_BINARY_DIR}/test/detach_runtime/test_detach_stale_threads
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --trace-path ${PROJECT_BINARY_DIR}/test/detach_runtime/peak-stale-reattach-trace.csv
                    --timeout 90
                    --stale-threads 48
                    --stale-calls 2048
                    --
                    --active-threads 16
                    --stale-threads 48
                    --stale-calls 2048
                    --stale-ready-timeout 30
                    --active-after-stale
                    --seconds 3)
        set_tests_properties(test_detach_stale_threads_reattach_strict
            PROPERTIES
                PASS_REGULAR_EXPRESSION "stale_threads_trace_check_ok"
                TIMEOUT 100)
    endif()

    if(PEAK_ENABLE_FORTRAN_TESTS)
    # Add test of dgemm
    add_subdirectory(dgemm)
    add_test(NAME test_dgemm COMMAND ${PROJECT_BINARY_DIR}/test/dgemm/test_dgemm)
    set_tests_properties(test_dgemm
        PROPERTIES
            ENVIRONMENT "PEAK_TARGET=dgemm_,main,dummy;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
    )
    set_tests_properties(test_dgemm
        PROPERTIES
            PASS_REGULAR_EXPRESSION "dgemm_\\|[ \t]+100000\\|"
    )
    add_test(NAME test_non_mpi_fake_rank_default_activation
        COMMAND ${PROJECT_BINARY_DIR}/test/dgemm/test_dgemm)
    set_tests_properties(test_non_mpi_fake_rank_default_activation
        PROPERTIES
            ENVIRONMENT "PMI_RANK=0;PEAK_TARGET=dgemm_;PEAK_OUTPUT_AGGREGATION=local;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
            PASS_REGULAR_EXPRESSION "dgemm_\\|[ \t]+100000\\|")

    # Add test of TARGET_CONFIG
    add_test(NAME test_target_config COMMAND ${PROJECT_BINARY_DIR}/test/dgemm/test_dgemm)
    set_tests_properties(test_target_config
        PROPERTIES
            ENVIRONMENT "PEAK_TARGET_GROUP=BLAS;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
    )
    set_tests_properties(test_target_config
        PROPERTIES
            PASS_REGULAR_EXPRESSION "dgemm_\\|[ \t]+100000\\|"
    )

    # Add test of config_file
    add_test(NAME test_config_file COMMAND ${PROJECT_BINARY_DIR}/test/dgemm/test_dgemm)
    set_tests_properties(test_config_file
        PROPERTIES
            ENVIRONMENT "PEAK_TARGET_FILE=${PEAK_TARGET_CONFIG_PATH};${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
    )
    set_tests_properties(test_config_file
        PROPERTIES
            PASS_REGULAR_EXPRESSION "dgemm_\\|[ \t]+100000\\|"
    )
    endif()

    # Add test of sdot
    add_subdirectory(sdot)
    add_test(NAME test_sdot COMMAND ${PROJECT_BINARY_DIR}/test/sdot/test_sdot)
    if(OpenMP_FOUND)
        set_tests_properties(test_sdot
            PROPERTIES
                ENVIRONMENT "OMP_NUM_THREADS=${N_CPU};PEAK_TARGET=cblas_sdot,main;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
        )
    else()
        set_tests_properties(test_sdot
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=cblas_sdot,main;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
        )
    endif()
    set_tests_properties(test_sdot
        PROPERTIES
        PASS_REGULAR_EXPRESSION "cblas_sdot\\|[ \t]+1000000\\|"
    )

    # Add test of sleep
    add_subdirectory(sleep)
    add_test(NAME test_sleep COMMAND ${PROJECT_BINARY_DIR}/test/sleep/test_sleep)
    if(OpenMP_FOUND)
        set_tests_properties(test_sleep
            PROPERTIES
                ENVIRONMENT "OMP_NUM_THREADS=${N_CPU};PEAK_TARGET=main,my_sleep_func;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
        )
    else()
        set_tests_properties(test_sleep
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=main,my_sleep_func;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
        )
    endif()
    set_tests_properties(test_sleep
        PROPERTIES
            PASS_REGULAR_EXPRESSION "my_sleep_func\\|[ \t]+1000\\|.*my_sleep_func\\|[ \t]+10\\."
    )
    if(CMAKE_SYSTEM_NAME MATCHES "Linux")
        set(_PEAK_REPORT_PRELOAD_ENV LD_PRELOAD)
    elseif(CMAKE_SYSTEM_NAME MATCHES "Darwin")
        set(_PEAK_REPORT_PRELOAD_ENV DYLD_INSERT_LIBRARIES)
    endif()
    if(_PEAK_REPORT_PRELOAD_ENV)
        add_test(NAME test_report_format
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/report/run_report_format_check.py
                    --exe $<TARGET_FILE:test_sleep>
                    --libpeak $<TARGET_FILE:peak>
                    --preload-env ${_PEAK_REPORT_PRELOAD_ENV})
        set_tests_properties(test_report_format
            PROPERTIES
                PASS_REGULAR_EXPRESSION "report_format_check_ok"
                TIMEOUT 35)
    endif()
    add_test(NAME test_verbosity_quiet_keeps_report COMMAND ${PROJECT_BINARY_DIR}/test/sleep/test_sleep)
    set_tests_properties(test_verbosity_quiet_keeps_report
        PROPERTIES
            ENVIRONMENT "PEAK_TARGET=my_sleep_func;PEAK_VERBOSITY=quiet;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
            PASS_REGULAR_EXPRESSION "PEAK Library")
    add_test(NAME test_verbosity_silent_suppresses_report COMMAND ${PROJECT_BINARY_DIR}/test/sleep/test_sleep)
    set_tests_properties(test_verbosity_silent_suppresses_report
        PROPERTIES
            ENVIRONMENT "PEAK_TARGET=my_sleep_func;PEAK_VERBOSITY=silent;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
            FAIL_REGULAR_EXPRESSION "PEAK Library|function statistics|Estimated overhead")
    if(NOT PEAK_GUM_PEAK_API_AVAILABLE)
        add_test(NAME test_initial_attach_strict_stock_gum COMMAND ${PROJECT_BINARY_DIR}/test/sleep/test_sleep)
        set_tests_properties(test_initial_attach_strict_stock_gum
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=my_sleep_func;PEAK_REQUIRE_SAFE_DETACH=1;${HEARTBEAT_OFF_ENV};PEAK_STATSLOG_PATH=${CMAKE_CURRENT_BINARY_DIR}/peak_initial_attach_strict_statslog;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "skipping initial Gum attach.*my_sleep_func.*missing-gum-api"
                FAIL_REGULAR_EXPRESSION "my_sleep_func\\|[ \t]+[1-9][0-9]*\\|"
        )
    endif()

    # Add test of recursive
    add_subdirectory(recursive)
    add_test(NAME test_recursive COMMAND ${PROJECT_BINARY_DIR}/test/recursive/test_recursive)
    set_tests_properties(test_recursive
        PROPERTIES
            ENVIRONMENT "PEAK_TARGET=functionA,functionB;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
    )

    # Verify both startup-loaded and runtime-loaded FFTW group targets.
    add_subdirectory(fftw)
    add_test(NAME test_fftw COMMAND ${PROJECT_BINARY_DIR}/test/fftw/test_fftw)
    set_tests_properties(test_fftw
        PROPERTIES
            ENVIRONMENT "PEAK_TARGET=;PEAK_TARGET_FILE=;PEAK_TARGET_GROUP=FFTW;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
            PASS_REGULAR_EXPRESSION "rfftwnd_print_plan\\|[ \t]+1\\|.*rfftwnd_threads_one_complex_to_real\\|[ \t]+1\\|"
    )

    if(PEAK_GUM_PEAK_API_AVAILABLE AND
       CMAKE_SYSTEM_NAME MATCHES "Linux" AND
       TARGET test_fftw_runtime_dlopen)
        add_test(NAME test_fftw_runtime_dlopen_first_call
            COMMAND $<TARGET_FILE:test_fftw_runtime_dlopen>
                    $<TARGET_FILE:test_fftw_runtime_provider>
        )
        set_tests_properties(test_fftw_runtime_dlopen_first_call
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=;PEAK_TARGET_FILE=;PEAK_TARGET_GROUP=FFTW;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fftw_malloc[*]*\\|[ \t]+1\\|.*fftw_free[*]*\\|[ \t]+1\\|"
                TIMEOUT 30
        )

        add_test(NAME test_dlopen_queue_owned_reference
            COMMAND $<TARGET_FILE:test_fftw_runtime_dlopen>
                    $<TARGET_FILE:test_fftw_runtime_provider>
                    close
        )
        set_tests_properties(test_dlopen_queue_owned_reference
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_runtime_intentionally_missing;PEAK_TARGET_FILE=;PEAK_TARGET_GROUP=;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fftw_runtime_dlopen_ok mode=close queue_owned_reference=1"
                TIMEOUT 30
        )

        add_test(NAME test_dlopen_deferred_concurrent_stress
            COMMAND $<TARGET_FILE:test_fftw_runtime_dlopen>
                    $<TARGET_FILE:test_fftw_runtime_provider>
                    stress
        )
        set_tests_properties(test_dlopen_deferred_concurrent_stress
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_runtime_intentionally_missing;PEAK_TARGET_FILE=;PEAK_TARGET_GROUP=;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fftw_runtime_dlopen_ok mode=stress threads=32 iterations=200"
                TIMEOUT 60
        )

        add_test(NAME test_fftw_runtime_duplicate_target_group
            COMMAND $<TARGET_FILE:test_fftw_runtime_dlopen>
                    $<TARGET_FILE:test_fftw_runtime_provider>
        )
        set_tests_properties(test_fftw_runtime_duplicate_target_group
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=fftw_malloc;PEAK_TARGET_FILE=;PEAK_TARGET_GROUP=FFTW;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fftw_malloc[*]*\\|[ \t]+1\\|.*fftw_free[*]*\\|[ \t]+1\\|"
                FAIL_REGULAR_EXPRESSION "fftw_malloc[*]*\\|[ \t]+1\\|.*fftw_malloc[*]*\\|[ \t]+1\\|"
                TIMEOUT 30
        )

        add_test(NAME test_fftw_startup_alias_single_listener
            COMMAND $<TARGET_FILE:test_fftw_runtime_dlopen>
                    $<TARGET_FILE:test_fftw_runtime_provider>
        )
        set_tests_properties(test_fftw_startup_alias_single_listener
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=;PEAK_TARGET_FILE=;PEAK_TARGET_GROUP=FFTW;${HEARTBEAT_OFF_ENV};LD_PRELOAD=$<TARGET_FILE:test_fftw_runtime_provider>:${PROJECT_BINARY_DIR}/src/libpeak.so"
                PASS_REGULAR_EXPRESSION "fftw_malloc[*]*\\|[ \t]+1\\|.*fftw_free[*]*\\|[ \t]+1\\|"
                FAIL_REGULAR_EXPRESSION "fftw_alloc_real[*]*\\|[ \t]+[1-9][0-9]*\\|"
                TIMEOUT 30
        )

        add_test(NAME test_fftw_runtime_dependency_first_call
            COMMAND $<TARGET_FILE:test_fftw_runtime_dlopen>
                    $<TARGET_FILE:test_fftw_runtime_consumer>
        )
        set_tests_properties(test_fftw_runtime_dependency_first_call
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=;PEAK_TARGET_FILE=;PEAK_TARGET_GROUP=FFTW;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fftw_malloc[*]*\\|[ \t]+1\\|.*fftw_free[*]*\\|[ \t]+1\\|"
                TIMEOUT 30
        )

        add_test(NAME test_fftw_runtime_mixed_scope
            COMMAND $<TARGET_FILE:test_fftw_runtime_dlopen>
                    $<TARGET_FILE:test_fftw_runtime_provider>
                    mixed
        )
        set_tests_properties(test_fftw_runtime_mixed_scope
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_runtime_non_fftw_target;PEAK_TARGET_FILE=;PEAK_TARGET_GROUP=FFTW;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "peak_runtime_non_fftw_target[*]*\\|[ \t]+2\\|.*fftw_malloc[*]*\\|[ \t]+1\\|.*fftw_free[*]*\\|[ \t]+1\\|"
                TIMEOUT 30
        )

        add_test(NAME test_fftw_runtime_deferred_repeat
            COMMAND $<TARGET_FILE:test_fftw_runtime_dlopen>
                    $<TARGET_FILE:test_fftw_runtime_provider>
                    retry
        )
        set_tests_properties(test_fftw_runtime_deferred_repeat
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_runtime_non_fftw_target;PEAK_TARGET_FILE=;PEAK_TARGET_GROUP=FFTW;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "peak_runtime_non_fftw_target[*]*\\|[ \t]+2\\|.*fftw_malloc[*]*\\|[ \t]+2\\|.*fftw_free[*]*\\|[ \t]+2\\|"
                TIMEOUT 30
        )

        add_test(NAME test_fftw_runtime_selected_targets_fast_path
            COMMAND $<TARGET_FILE:test_fftw_runtime_dlopen>
                    $<TARGET_FILE:test_fftw_runtime_provider>
                    fast
        )
        set_tests_properties(test_fftw_runtime_selected_targets_fast_path
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=fftw_malloc,fftw_free;PEAK_TARGET_FILE=;PEAK_TARGET_GROUP=;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fftw_malloc[*]*\\|[ \t]+1\\|.*fftw_free[*]*\\|[ \t]+1\\|"
                TIMEOUT 30
        )

        add_test(NAME test_fftw_runtime_unrelated_probe_fast_path
            COMMAND $<TARGET_FILE:test_fftw_runtime_dlopen>
                    $<TARGET_FILE:test_fftw_runtime_provider>
                    probe
                    $<TARGET_FILE:test_fftw_runtime_unrelated>
        )
        set_tests_properties(test_fftw_runtime_unrelated_probe_fast_path
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=;PEAK_TARGET_FILE=;PEAK_TARGET_GROUP=FFTW;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fftw_malloc[*]*\\|[ \t]+1\\|.*fftw_free[*]*\\|[ \t]+1\\|"
                TIMEOUT 30
        )

        add_test(NAME test_fftw_runtime_group_provider_cache
            COMMAND $<TARGET_FILE:test_fftw_runtime_dlopen>
                    $<TARGET_FILE:test_fftw_runtime_provider>
                    fast
        )

        if(PEAK_GUM_PEAK_EXACT_ATTACH_API_AVAILABLE AND
           CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
            add_test(NAME test_fftw_runtime_tail_jump_exact_entry
                COMMAND $<TARGET_FILE:test_fftw_runtime_dlopen>
                        $<TARGET_FILE:test_fftw_runtime_tail_jump_provider>
                        tail
            )
            set_tests_properties(test_fftw_runtime_tail_jump_exact_entry
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=;PEAK_TARGET_FILE=;PEAK_TARGET_GROUP=FFTW;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                    PASS_REGULAR_EXPRESSION "fftw_malloc[*]*\\|[ \t]+1\\|.*fftw_free[*]*\\|[ \t]+1\\|"
                    FAIL_REGULAR_EXPRESSION "fftw_malloc[*]*\\|[ \t]+[2-9][0-9]*\\||fftw_free[*]*\\|[ \t]+[2-9][0-9]*\\|"
                    TIMEOUT 30
            )
        endif()
        set_tests_properties(test_fftw_runtime_group_provider_cache
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=;PEAK_TARGET_FILE=;PEAK_TARGET_GROUP=FFTW;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fftw_malloc[*]*\\|[ \t]+1\\|.*fftw_free[*]*\\|[ \t]+1\\|"
                TIMEOUT 30
        )

        add_test(NAME test_fftw_runtime_extension_first_call
            COMMAND $<TARGET_FILE:test_fftw_runtime_dlopen>
                    $<TARGET_FILE:test_fftw_runtime_provider>
                    extension
                    $<TARGET_FILE:test_fftw_runtime_extension>
        )
        set_tests_properties(test_fftw_runtime_extension_first_call
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=;PEAK_TARGET_FILE=;PEAK_TARGET_GROUP=FFTW;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fftw_malloc[*]*\\|[ \t]+1\\|.*fftw_free[*]*\\|[ \t]+1\\|.*fftw_mpi_init[*]*\\|[ \t]+1\\|"
                TIMEOUT 30
        )

        add_test(NAME test_fftw_runtime_deferred_cache_repeat
            COMMAND $<TARGET_FILE:test_fftw_runtime_dlopen>
                    $<TARGET_FILE:test_fftw_runtime_provider>
                    retry-fast
        )
        set_tests_properties(test_fftw_runtime_deferred_cache_repeat
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=;PEAK_TARGET_FILE=;PEAK_TARGET_GROUP=FFTW;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fftw_malloc[*]*\\|[ \t]+2\\|.*fftw_free[*]*\\|[ \t]+2\\|"
                TIMEOUT 30
        )

        add_test(NAME test_fftw2_runtime_threads_first_call
            COMMAND $<TARGET_FILE:test_fftw_runtime_dlopen>
                    $<TARGET_FILE:test_fftw2_runtime_threads_provider>
                    single
                    fftw_threads
        )
        set_tests_properties(test_fftw2_runtime_threads_first_call
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=;PEAK_TARGET_FILE=;PEAK_TARGET_GROUP=FFTW;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fftw_threads[*]*\\|[ \t]+1\\|"
                TIMEOUT 30
        )

        add_test(NAME test_rfftw2_runtime_threads_first_call
            COMMAND $<TARGET_FILE:test_fftw_runtime_dlopen>
                    $<TARGET_FILE:test_rfftw2_runtime_threads_provider>
                    single
                    rfftw_threads
        )
        set_tests_properties(test_rfftw2_runtime_threads_first_call
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=;PEAK_TARGET_FILE=;PEAK_TARGET_GROUP=FFTW;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "rfftw_threads[*]*\\|[ \t]+1\\|"
                TIMEOUT 30
        )

        add_test(NAME test_dlopen_fork_child_pid_guard
            COMMAND $<TARGET_FILE:test_dlopen_fork_child_pid_guard>)
        set_tests_properties(test_dlopen_fork_child_pid_guard
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=;PEAK_TARGET_FILE=;PEAK_TARGET_GROUP=FFTW;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "dlopen_fork_child_pid_guard_ok"
                TIMEOUT 15
        )

        add_test(NAME test_fftw_dlopen_cancellation_cleanup
            COMMAND $<TARGET_FILE:test_fftw_dlopen_cancellation>
                    $<TARGET_FILE:test_fftw_runtime_provider>)
        set_tests_properties(test_fftw_dlopen_cancellation_cleanup
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=;PEAK_TARGET_FILE=;PEAK_TARGET_GROUP=FFTW;${HEARTBEAT_OFF_ENV};PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_TEST_ENABLE_STRICT_GATE_DELAY=1;PEAK_TEST_STRICT_GATE_DELAY_US=250000;${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "fftw_dlopen_cancellation_cleanup_ok"
                TIMEOUT 15)
    endif()

    if(MPI_FOUND)
        add_subdirectory(dgemm_mpi)
        add_test(NAME test_post_init_without_mpi_diagnostic
            COMMAND $<TARGET_FILE:test_mpi_init_no_completion>)
        set_tests_properties(test_post_init_without_mpi_diagnostic
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_mpi_init_no_completion_target;PEAK_MPI_ACTIVATION_POLICY=post-init;PEAK_VERBOSITY=warn;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "post-init activation was requested, but no interposed MPI_Init.*completion was observed"
                FAIL_REGULAR_EXPRESSION "mpi_init_no_completion_error|Caught signal|Segmentation fault|SIGSEGV|signal 11")
        add_test(NAME test_post_init_without_mpi_explicit_exit_diagnostic
            COMMAND $<TARGET_FILE:test_mpi_init_no_completion> exit)
        set_tests_properties(
            test_post_init_without_mpi_explicit_exit_diagnostic
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_mpi_init_no_completion_target;PEAK_MPI_ACTIVATION_POLICY=post-init;PEAK_VERBOSITY=warn;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "post-init activation was requested, but no interposed MPI_Init.*completion was observed"
                FAIL_REGULAR_EXPRESSION "mpi_init_no_completion_error|Caught signal|Segmentation fault|SIGSEGV|signal 11")
        add_test(NAME test_mpi_activation_vs_exit_cancels_deferred_start
            COMMAND $<TARGET_FILE:test_mpi_activation_exit_race>)
        set_tests_properties(
            test_mpi_activation_vs_exit_cancels_deferred_start
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_mpi_activation_exit_race_target;PEAK_MPI_ACTIVATION_POLICY=post-init;PEAK_VERBOSITY=warn;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "mpi_activation_exit_race_ok"
                FAIL_REGULAR_EXPRESSION "mpi_activation_exit_race_error|Caught signal|Segmentation fault|SIGSEGV|signal 11"
                TIMEOUT 15)
        add_test(NAME test_mpi_activation_wait_is_bounded
            COMMAND $<TARGET_FILE:test_mpi_activation_exit_race> timeout)
        set_tests_properties(
            test_mpi_activation_wait_is_bounded
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_mpi_activation_exit_race_target;PEAK_MPI_ACTIVATION_POLICY=post-init;PEAK_RUNTIME_ACTIVATION_WAIT_TIMEOUT_MS=20;PEAK_VERBOSITY=warn;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "runtime activation did not complete after [0-9.]+ ms [(]timeout=20 ms; deadline expired[)].*mpi_activation_wait_timeout_ok"
                FAIL_REGULAR_EXPRESSION "mpi_activation_exit_race_error|Caught signal|Segmentation fault|SIGSEGV|signal 11"
                TIMEOUT 15)
        add_test(NAME test_mpi_activation_wait_cancellation
            COMMAND $<TARGET_FILE:test_mpi_activation_exit_race> cancel)
        set_tests_properties(
            test_mpi_activation_wait_cancellation
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_mpi_activation_exit_race_target;PEAK_MPI_ACTIVATION_POLICY=post-init;PEAK_RUNTIME_ACTIVATION_WAIT_TIMEOUT_MS=5000;PEAK_VERBOSITY=warn;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "mpi_activation_wait_cancellation_ok"
                FAIL_REGULAR_EXPRESSION "mpi_activation_exit_race_error|Caught signal|Segmentation fault|SIGSEGV|signal 11"
                TIMEOUT 15)
        add_test(NAME test_mpi_finalize_owner_wait_is_bounded
            COMMAND $<TARGET_FILE:test_mpi_finalize_owner_timeout>)
        set_tests_properties(
            test_mpi_finalize_owner_wait_is_bounded
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=main;PEAK_MPI_FINALIZE_OWNER_TIMEOUT_MS=10;PEAK_VERBOSITY=warn;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "MPI finalizer owner did not complete after [0-9.]+ ms [(]timeout=10 ms; deadline expired[)].*mpi_finalize_owner_timeout_ok"
                FAIL_REGULAR_EXPRESSION "mpi_finalize_owner_timeout_error|Caught signal|Segmentation fault|SIGSEGV|signal 11"
                TIMEOUT 15)
        add_test(NAME test_mpi_finalize_owner_wait_cancellation
            COMMAND $<TARGET_FILE:test_mpi_finalize_owner_timeout> cancel)
        set_tests_properties(
            test_mpi_finalize_owner_wait_cancellation
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=main;PEAK_MPI_FINALIZE_OWNER_TIMEOUT_MS=5000;PEAK_VERBOSITY=warn;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "mpi_finalize_owner_cancellation_ok"
                FAIL_REGULAR_EXPRESSION "mpi_finalize_owner_timeout_error|Caught signal|Segmentation fault|SIGSEGV|signal 11"
                TIMEOUT 15)
        set(_PEAK_MPI_TEST_NPROCS 2)
        if(MPIEXEC_MAX_NUMPROCS AND MPIEXEC_MAX_NUMPROCS LESS _PEAK_MPI_TEST_NPROCS)
            set(_PEAK_MPI_TEST_NPROCS ${MPIEXEC_MAX_NUMPROCS})
        endif()
        set(_PEAK_MPI_REPORT_TRANSPORT_NPROCS 3)
        set(_PEAK_MPI_REPORT_TRANSPORT_AVAILABLE TRUE)
        if(MPIEXEC_MAX_NUMPROCS AND
           MPIEXEC_MAX_NUMPROCS LESS _PEAK_MPI_REPORT_TRANSPORT_NPROCS)
            set(_PEAK_MPI_REPORT_TRANSPORT_AVAILABLE FALSE)
        endif()
        string(JOIN " " _PEAK_MPIEXEC_PREFLAGS_STRING ${MPIEXEC_PREFLAGS})
        string(JOIN " " _PEAK_MPIEXEC_POSTFLAGS_STRING ${MPIEXEC_POSTFLAGS})
        if(TARGET test_mpi_active_clock AND _PEAK_MPI_TEST_NPROCS EQUAL 2)
            add_test(NAME test_mpi_active_clock
                COMMAND ${Python3_EXECUTABLE}
                        ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_active_clock_check.py
                        --mpiexec ${MPIEXEC_EXECUTABLE}
                        --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                        --exe $<TARGET_FILE:test_mpi_active_clock>
                        --libpeak $<TARGET_FILE:peak>
                        "--preflags=${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                        "--postflags=${_PEAK_MPIEXEC_POSTFLAGS_STRING}")
            set_tests_properties(test_mpi_active_clock PROPERTIES TIMEOUT 65 PROCESSORS 2)
        endif()
        if(_PEAK_MPI_REPORT_TRANSPORT_AVAILABLE)
            add_test(NAME test_mpi_report_transport
                COMMAND ${MPIEXEC_EXECUTABLE}
                        ${MPIEXEC_NUMPROC_FLAG}
                        ${_PEAK_MPI_REPORT_TRANSPORT_NPROCS}
                        ${MPIEXEC_PREFLAGS}
                        ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_report_transport
                        ${MPIEXEC_POSTFLAGS})
            add_test(NAME test_mpi_report_transport_fail_closed
                COMMAND ${MPIEXEC_EXECUTABLE}
                        ${MPIEXEC_NUMPROC_FLAG}
                        ${_PEAK_MPI_REPORT_TRANSPORT_NPROCS}
                        ${MPIEXEC_PREFLAGS}
                        ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_report_transport
                        ${MPIEXEC_POSTFLAGS}
                        fail-closed
                        accounting-valid)
            set(_PEAK_MPI_ACTIVE_REQUEST_SUFFIXES
                allreduce reduce bcast)
            set(_PEAK_MPI_ACTIVE_REQUEST_LABELS
                hook-slot-min-hash
                sum-num-calls
                profile-control-ratio-owner)
            foreach(_peak_active_index RANGE 0 2)
                list(GET _PEAK_MPI_ACTIVE_REQUEST_SUFFIXES
                     ${_peak_active_index} _peak_active_suffix)
                list(GET _PEAK_MPI_ACTIVE_REQUEST_LABELS
                     ${_peak_active_index} _peak_active_label)
                add_test(
                    NAME test_mpi_report_transport_active_request_${_peak_active_suffix}
                    COMMAND ${MPIEXEC_EXECUTABLE}
                            ${MPIEXEC_NUMPROC_FLAG}
                            ${_PEAK_MPI_REPORT_TRANSPORT_NPROCS}
                            ${MPIEXEC_PREFLAGS}
                            ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_report_transport
                            ${MPIEXEC_POSTFLAGS}
                            active-request-fail-closed
                            ${_peak_active_label})
                set_tests_properties(
                    test_mpi_report_transport_active_request_${_peak_active_suffix}
                    PROPERTIES
                        PASS_REGULAR_EXPRESSION "mpi_report_transport_active_request_fail_closed_ok"
                        TIMEOUT 30)
            endforeach()
            set_tests_properties(test_mpi_report_transport
                PROPERTIES
                    PASS_REGULAR_EXPRESSION "mpi_report_transport_ok"
                    TIMEOUT 30)
            set_tests_properties(test_mpi_report_transport_fail_closed
                PROPERTIES
                    PASS_REGULAR_EXPRESSION "mpi_report_transport_fail_closed_ok"
                    TIMEOUT 30)
        endif()
        add_test(NAME test_dgemm_mpi
            COMMAND ${MPIEXEC_EXECUTABLE}
                    ${MPIEXEC_NUMPROC_FLAG} ${_PEAK_MPI_TEST_NPROCS}
                    ${MPIEXEC_PREFLAGS}
                    ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_dgemm_mpi
                    ${MPIEXEC_POSTFLAGS})
        foreach(_peak_mpi_init_mode
                mpi-init
                pmpi-init
                mpi-init-thread
                pmpi-init-thread)
            add_test(NAME test_mpi_init_post_init_activation_${_peak_mpi_init_mode}
                COMMAND ${MPIEXEC_EXECUTABLE}
                        ${MPIEXEC_NUMPROC_FLAG} ${_PEAK_MPI_TEST_NPROCS}
                        ${MPIEXEC_PREFLAGS}
                        $<TARGET_FILE:test_mpi_init_deferred_activation>
                        ${_peak_mpi_init_mode}
                        post-init
                        ${MPIEXEC_POSTFLAGS})
            set_tests_properties(
                test_mpi_init_post_init_activation_${_peak_mpi_init_mode}
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_init_deferred_target;PEAK_MPI_ACTIVATION_POLICY=post-init;PEAK_OUTPUT_AGGREGATION=local;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                    PASS_REGULAR_EXPRESSION "mpi_init_activation_policy_ok mode=${_peak_mpi_init_mode} policy=post-init"
                    FAIL_REGULAR_EXPRESSION "mpi_init_deferred_activation_error|Caught signal|Segmentation fault|SIGSEGV|signal 11"
                    TIMEOUT 30)
        endforeach()
        add_test(NAME test_mpi_init_default_immediate_activation
            COMMAND ${MPIEXEC_EXECUTABLE}
                    ${MPIEXEC_NUMPROC_FLAG} ${_PEAK_MPI_TEST_NPROCS}
                    ${MPIEXEC_PREFLAGS}
                    $<TARGET_FILE:test_mpi_init_deferred_activation>
                    mpi-init-thread
                    immediate
                    ${MPIEXEC_POSTFLAGS})
        set_tests_properties(test_mpi_init_default_immediate_activation
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_mpi_init_deferred_target;PEAK_OUTPUT_AGGREGATION=local;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "mpi_init_activation_policy_ok mode=mpi-init-thread policy=immediate"
                FAIL_REGULAR_EXPRESSION "mpi_init_deferred_activation_error|Caught signal|Segmentation fault|SIGSEGV|signal 11"
                TIMEOUT 30)
        add_test(NAME test_mpi_init_invalid_policy_falls_back_immediate
            COMMAND ${MPIEXEC_EXECUTABLE}
                    ${MPIEXEC_NUMPROC_FLAG} ${_PEAK_MPI_TEST_NPROCS}
                    ${MPIEXEC_PREFLAGS}
                    $<TARGET_FILE:test_mpi_init_deferred_activation>
                    mpi-init
                    immediate
                    ${MPIEXEC_POSTFLAGS})
        set_tests_properties(test_mpi_init_invalid_policy_falls_back_immediate
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_mpi_init_deferred_target;PEAK_MPI_ACTIVATION_POLICY=invalid;PEAK_OUTPUT_AGGREGATION=local;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "mpi_init_activation_policy_ok mode=mpi-init policy=immediate"
                FAIL_REGULAR_EXPRESSION "mpi_init_deferred_activation_error|Caught signal|Segmentation fault|SIGSEGV|signal 11"
                TIMEOUT 30)
        add_test(NAME test_mpi_init_post_init_singleton
            COMMAND $<TARGET_FILE:test_mpi_init_deferred_activation>
                    mpi-init
                    post-init)
        set_tests_properties(test_mpi_init_post_init_singleton
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_mpi_init_deferred_target;PEAK_MPI_ACTIVATION_POLICY=post-init;PEAK_OUTPUT_AGGREGATION=local;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "mpi_init_activation_policy_ok mode=mpi-init policy=post-init"
                FAIL_REGULAR_EXPRESSION "mpi_init_deferred_activation_error|Caught signal|Segmentation fault|SIGSEGV|signal 11"
                TIMEOUT 30)
        add_test(NAME test_mpi_init_failure_falls_back_non_mpi
            COMMAND $<TARGET_FILE:test_mpi_init_deferred_activation>
                    synthetic-failure
                    post-init)
        set_tests_properties(test_mpi_init_failure_falls_back_non_mpi
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=peak_mpi_init_deferred_target;PEAK_MPI_ACTIVATION_POLICY=post-init;PEAK_OUTPUT_AGGREGATION=local;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
                PASS_REGULAR_EXPRESSION "mpi_init_activation_policy_ok mode=synthetic-failure policy=post-init"
                FAIL_REGULAR_EXPRESSION "mpi_init_deferred_activation_error|Caught signal|Segmentation fault|SIGSEGV|signal 11"
                TIMEOUT 30)
        if(CMAKE_SYSTEM_NAME MATCHES "Linux")
            foreach(_peak_mpi_chain_mode mpi-init mpi-init-thread)
                if(_peak_mpi_chain_mode STREQUAL "mpi-init")
                    set(_peak_mpi_chain_symbol MPI_Init)
                else()
                    set(_peak_mpi_chain_symbol MPI_Init_thread)
                endif()
                add_test(NAME test_mpi_init_wrapper_chain_${_peak_mpi_chain_mode}
                    COMMAND ${MPIEXEC_EXECUTABLE}
                            ${MPIEXEC_NUMPROC_FLAG} ${_PEAK_MPI_TEST_NPROCS}
                            ${MPIEXEC_PREFLAGS}
                            $<TARGET_FILE:test_mpi_init_deferred_activation>
                            ${_peak_mpi_chain_mode}
                            post-init
                            ${MPIEXEC_POSTFLAGS})
                set_tests_properties(
                    test_mpi_init_wrapper_chain_${_peak_mpi_chain_mode}
                    PROPERTIES
                        ENVIRONMENT "PEAK_TARGET=peak_mpi_init_deferred_target;PEAK_MPI_ACTIVATION_POLICY=post-init;PEAK_OUTPUT_AGGREGATION=local;${HEARTBEAT_OFF_ENV};LD_PRELOAD=$<TARGET_FILE:peak>:$<TARGET_FILE:test_mpi_init_chain_wrapper>"
                        PASS_REGULAR_EXPRESSION "mpi_init_chain_wrapper_seen symbol=${_peak_mpi_chain_symbol}"
                        FAIL_REGULAR_EXPRESSION "mpi_init_chain_wrapper_error|mpi_init_deferred_activation_error|Caught signal|Segmentation fault|SIGSEGV|signal 11"
                        TIMEOUT 30)
            endforeach()
        endif()
        add_test(NAME test_mpi_exit_before_finalize
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode no-finalize
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}")
        add_test(NAME test_mpi_no_finalize_nonzero_exit
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode no-finalize-nonzero
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}")
        add_test(NAME test_mpi_no_finalize_nonzero_return
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode no-finalize-return-nonzero
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}")
        add_test(NAME test_mpi_finalize_clean_exit
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode finalize-clean
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}")
        add_test(NAME test_mpi_finalize_clean_exit_output_local
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode finalize-clean-output-local
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}")
        set(_PEAK_MPI_REPORT_SIGNAL_TESTS)
        foreach(_peak_report_phase IN ITEMS before after)
            foreach(_peak_report_signal IN ITEMS term int kill)
                string(TOUPPER "${_peak_report_signal}"
                       _peak_report_signal_upper)
                set(_peak_report_signal_test
                    "test_mpi_report_atomic_${_peak_report_phase}_${_peak_report_signal}")
                add_test(NAME ${_peak_report_signal_test}
                    COMMAND ${Python3_EXECUTABLE}
                            ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                            --mpiexec ${MPIEXEC_EXECUTABLE}
                            --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                            --nprocs ${_PEAK_MPI_TEST_NPROCS}
                            --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                            --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                            --mode finalize-clean-output-local
                            --report-signal-phase=${_peak_report_phase}-publish
                            --report-signal=${_peak_report_signal_upper}
                            --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                            --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}"
                            --timeout 12)
                list(APPEND _PEAK_MPI_REPORT_SIGNAL_TESTS
                     ${_peak_report_signal_test})
            endforeach()
        endforeach()
        add_test(NAME test_mpi_finalize_clean_exit_output_mpi
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode finalize-clean-output-mpi
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}")
        add_test(NAME test_mpi_finalize_publishes_output_before_root_return
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode finalize-clean-output-mpi-publish-before-root-return
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}")
        add_test(NAME test_mpi_report_owner_tuples
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_report_reduction_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_report_reduction
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}")
        add_test(NAME test_mpi_finalize_clean_exit_output_mpi_reducer_fail
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode finalize-clean-output-mpi-reducer-fail
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}"
                    --timeout 15)
        add_test(NAME test_mpi_finalize_clean_exit_output_mpi_writer_fail
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode finalize-clean-output-mpi-writer-fail
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}")
        set(_PEAK_MPI_TUPLE_FAIL_SUFFIXES owner validity local_rank counts)
        set(_PEAK_MPI_TUPLE_FAIL_LABELS
            profile-control-ratio-owner
            profile-control-ratio-tuple-valid
            profile-control-ratio-tuple-local-ranks
            profile-control-ratio-tuple-counts)
        foreach(_peak_fail_index RANGE 0 3)
            list(GET _PEAK_MPI_TUPLE_FAIL_SUFFIXES ${_peak_fail_index} _peak_fail_suffix)
            list(GET _PEAK_MPI_TUPLE_FAIL_LABELS ${_peak_fail_index} _peak_fail_label)
            add_test(NAME test_mpi_report_bcast_fail_${_peak_fail_suffix}
                COMMAND ${Python3_EXECUTABLE}
                        ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                        --mpiexec ${MPIEXEC_EXECUTABLE}
                        --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                        --nprocs ${_PEAK_MPI_TEST_NPROCS}
                        --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                        --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                        --mode finalize-clean-output-mpi-reducer-fail
                        --reducer-fail-label ${_peak_fail_label}
                        --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                        --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}"
                        --timeout 15)
        endforeach()
        add_test(NAME test_mpi_finalize_clean_exit_output_mpi_real_finalize_default
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode finalize-clean-output-mpi-real-finalize-default
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}")
        add_test(NAME test_mpi_finalize_clean_exit_output_mpi_completion_warn
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode finalize-clean-output-mpi-completion-warn
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}")
        add_test(NAME test_mpi_finalize_clean_exit_output_mpi_real_finalize_explicit
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode finalize-clean-output-mpi-real-finalize-explicit
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}")
        add_test(NAME test_mpi_finalize_clean_exit_output_mpi_strict_detach
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode finalize-clean-output-mpi
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}"
                    --require-pinned-finalize
                    --require-detach-trace
                    --timeout 45)
        add_test(NAME test_mpi_finalize_target_is_not_self_profiled
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode finalize-clean-output-mpi
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}"
                    --include-finalize-target
                    --forbid-stats-function MPI_Finalize)
        add_test(NAME test_mpi_finalize_clean_exit_output_socket_bad_host
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode finalize-clean-output-socket-bad-host
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}"
                    --timeout 10)
        add_test(NAME test_mpi_finalize_clean_exit_output_socket_token_mismatch
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode finalize-clean-output-socket-token-mismatch
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}"
                    --timeout 10)
        add_test(NAME test_mpi_finalize_clean_exit_output_socket_bad_host_no_fallback
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode finalize-clean-output-socket-bad-host-no-fallback
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}"
                    --timeout 10)
        add_test(NAME test_mpi_finalize_clean_exit_output_socket_token_mismatch_no_fallback
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode finalize-clean-output-socket-token-mismatch-no-fallback
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}"
                    --timeout 10)
        add_test(NAME test_mpi_finalize_clean_exit_output_socket_release_fail
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode finalize-clean-output-socket-release-fail
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}"
                    --timeout 30)
        add_test(NAME test_mpi_finalize_socket_post_work
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode finalize-socket-post-work
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}"
                    --timeout 30)
        add_test(NAME test_mpi_finalize_defer_post_work
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode finalize-defer-post-work
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}")
        add_test(NAME test_mpi_finalize_defer_socket_post_work
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode finalize-defer-socket-post-work
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}"
                    --timeout 30)
        add_test(NAME test_mpi_finalize_then_nonzero_exit
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode finalize-nonzero
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}")
        add_test(NAME test_mpi_subset_finalize_then_nonzero_exit
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode subset-finalize-nonzero
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}")
        add_test(NAME test_mpi_subset_finalize_clean_exit
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode subset-finalize-clean
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}")
        add_test(NAME test_mpi_subset_finalize_clean_exit_output_mpi
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode subset-finalize-clean-collective
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}")
        add_test(NAME test_mpi_subset_finalize_handoff
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode subset-finalize-handoff
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}"
                    --timeout 10)
        add_test(NAME test_mpi_finalize_then_nonzero_return
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/dgemm_mpi/run_mpi_lifecycle_check.py
                    --mpiexec ${MPIEXEC_EXECUTABLE}
                    --nproc-flag=${MPIEXEC_NUMPROC_FLAG}
                    --nprocs ${_PEAK_MPI_TEST_NPROCS}
                    --exe ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_mpi_exit_before_finalize
                    --libpeak ${PROJECT_BINARY_DIR}/src/libpeak.so
                    --mode finalize-return-nonzero
                    --preflags="${_PEAK_MPIEXEC_PREFLAGS_STRING}"
                    --postflags="${_PEAK_MPIEXEC_POSTFLAGS_STRING}")
        if(PEAK_GUM_PEAK_PC_API_AVAILABLE AND TARGET peak_detach_helper)
            add_test(NAME test_dgemm_mpi_strict
                COMMAND ${MPIEXEC_EXECUTABLE}
                        ${MPIEXEC_NUMPROC_FLAG} ${_PEAK_MPI_TEST_NPROCS}
                        ${MPIEXEC_PREFLAGS}
                        ${PROJECT_BINARY_DIR}/test/dgemm_mpi/test_dgemm_mpi
                        500000
                        ${MPIEXEC_POSTFLAGS})
        endif()
        math(EXPR N_CPU_DIV2 "${N_CPU}/2")
        if(OpenMP_FOUND)
            set_tests_properties(test_dgemm_mpi
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=${N_CPU_DIV2};PEAK_TARGET=cblas_dgemm,main;PEAK_MPI_COLLECTIVE_OUTPUT=1;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
            )
            set_tests_properties(test_mpi_exit_before_finalize
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_no_finalize_nonzero_exit
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_no_finalize_nonzero_return
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_local
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_mpi
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_publishes_output_before_root_return
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_mpi_reducer_fail
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_mpi_writer_fail
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_mpi_real_finalize_default
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_mpi_completion_warn
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_mpi_real_finalize_explicit
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_mpi_strict_detach
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;PEAK_MPI_EXIT_LOOPS=200000;PEAK_MAX_NUM_THREADS=64;PEAK_ENABLE_PER_TARGET_HEARTBEAT=1;PEAK_ENABLE_GLOBAL_HEARTBEAT=0;PEAK_ENABLE_REATTACH=0;PEAK_COST=0.000000000001;PEAK_DETACH_COUNT=1;PEAK_OVERHEAD_RATIO=0.000001;PEAK_HEARTBEAT_INTERVAL=0.001;PEAK_HIBERNATION_CYCLE=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_TRACE_PATH=${PROJECT_BINARY_DIR}/test/dgemm_mpi/mpi-finalize-strict-trace.csv"
            )
            set_tests_properties(test_mpi_finalize_target_is_not_self_profiled
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_socket_bad_host
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_socket_token_mismatch
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_socket_bad_host_no_fallback
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_socket_token_mismatch_no_fallback
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_socket_release_fail
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_socket_post_work
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_defer_post_work
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_defer_socket_post_work
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_then_nonzero_exit
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_subset_finalize_then_nonzero_exit
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_subset_finalize_clean_exit
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_subset_finalize_clean_exit_output_mpi
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_subset_finalize_handoff
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_then_nonzero_return
                PROPERTIES
                    ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            if(PEAK_GUM_PEAK_PC_API_AVAILABLE AND TARGET peak_detach_helper)
                set_tests_properties(test_dgemm_mpi_strict
                    PROPERTIES
                        ENVIRONMENT "OMP_NUM_THREADS=${N_CPU_DIV2};PEAK_TARGET=cblas_dgemm,main;PEAK_MPI_COLLECTIVE_OUTPUT=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_ENABLE_PER_TARGET_HEARTBEAT=1;PEAK_OVERHEAD_RATIO=0.000001;PEAK_HEARTBEAT_INTERVAL=0.005;PEAK_HIBERNATION_CYCLE=1;${PRELOAD_VAR}"
                        TIMEOUT 90
                )
            endif()
        else()
            set_tests_properties(test_dgemm_mpi
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=cblas_dgemm,main;PEAK_MPI_COLLECTIVE_OUTPUT=1;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
            )
            set_tests_properties(test_mpi_exit_before_finalize
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_no_finalize_nonzero_exit
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_no_finalize_nonzero_return
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_local
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_mpi
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_publishes_output_before_root_return
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_mpi_reducer_fail
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_mpi_writer_fail
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_mpi_real_finalize_default
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_mpi_completion_warn
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_mpi_real_finalize_explicit
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_mpi_strict_detach
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;PEAK_MPI_EXIT_LOOPS=200000;PEAK_MAX_NUM_THREADS=64;PEAK_ENABLE_PER_TARGET_HEARTBEAT=1;PEAK_ENABLE_GLOBAL_HEARTBEAT=0;PEAK_ENABLE_REATTACH=0;PEAK_COST=0.000000000001;PEAK_DETACH_COUNT=1;PEAK_OVERHEAD_RATIO=0.000001;PEAK_HEARTBEAT_INTERVAL=0.001;PEAK_HIBERNATION_CYCLE=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_TRACE_PATH=${PROJECT_BINARY_DIR}/test/dgemm_mpi/mpi-finalize-strict-trace.csv"
            )
            set_tests_properties(test_mpi_finalize_target_is_not_self_profiled
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_socket_bad_host
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_socket_token_mismatch
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_socket_bad_host_no_fallback
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_socket_token_mismatch_no_fallback
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_clean_exit_output_socket_release_fail
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_socket_post_work
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_defer_post_work
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_defer_socket_post_work
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_then_nonzero_exit
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_subset_finalize_then_nonzero_exit
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_subset_finalize_clean_exit
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_subset_finalize_clean_exit_output_mpi
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_subset_finalize_handoff
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            set_tests_properties(test_mpi_finalize_then_nonzero_return
                PROPERTIES
                    ENVIRONMENT "PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}"
            )
            if(PEAK_GUM_PEAK_PC_API_AVAILABLE AND TARGET peak_detach_helper)
                set_tests_properties(test_dgemm_mpi_strict
                    PROPERTIES
                        ENVIRONMENT "PEAK_TARGET=cblas_dgemm,main;PEAK_MPI_COLLECTIVE_OUTPUT=1;PEAK_REQUIRE_SAFE_DETACH=1;PEAK_ENABLE_PER_TARGET_HEARTBEAT=1;PEAK_OVERHEAD_RATIO=0.000001;PEAK_HEARTBEAT_INTERVAL=0.005;PEAK_HIBERNATION_CYCLE=1;${PRELOAD_VAR}"
                        TIMEOUT 90
                )
            endif()
        endif()
        set_tests_properties(${_PEAK_MPI_REPORT_SIGNAL_TESTS}
            PROPERTIES
                ENVIRONMENT "OMP_NUM_THREADS=1;PEAK_TARGET=peak_mpi_exit_target;${HEARTBEAT_OFF_ENV}")
        set_tests_properties(test_dgemm_mpi
            PROPERTIES
                PASS_REGULAR_EXPRESSION "cblas_dgemm[*]*\\|[ \t]+200\\|"
        )
        set(_PEAK_MPI_LIFECYCLE_FATAL_REGEX "Caught signal|Segmentation fault|SIGSEGV|signal 11|Fatal error|MPII_finalize|ofi_cq_read|hwloc")
        set(_PEAK_MPI_REPORT_SIGNAL_FATAL_REGEX
            "Segmentation fault|SIGSEGV|signal 11|MPII_finalize|ofi_cq_read|hwloc")
        set_tests_properties(test_mpi_exit_before_finalize
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=no-finalize"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 30)
        set_tests_properties(test_mpi_no_finalize_nonzero_exit
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=no-finalize-nonzero"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 30)
        set_tests_properties(test_mpi_no_finalize_nonzero_return
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=no-finalize-return-nonzero"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 30)
        set_tests_properties(test_mpi_finalize_clean_exit
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-clean"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 30)
        set_tests_properties(test_mpi_finalize_clean_exit_output_local
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-clean-output-local"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 30)
        set_tests_properties(${_PEAK_MPI_REPORT_SIGNAL_TESTS}
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_report_signal_atomicity_ok"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_REPORT_SIGNAL_FATAL_REGEX}"
                TIMEOUT 20)
        set_tests_properties(test_mpi_finalize_clean_exit_output_mpi
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-clean-output-mpi"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 30)
        set_tests_properties(test_mpi_finalize_publishes_output_before_root_return
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-clean-output-mpi-publish-before-root-return"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 30)
        set_tests_properties(test_mpi_report_owner_tuples
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_report_lines_ok"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 30)
        set_tests_properties(test_mpi_finalize_clean_exit_output_mpi_reducer_fail
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-clean-output-mpi-reducer-fail"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 30)
        set_tests_properties(test_mpi_finalize_clean_exit_output_mpi_writer_fail
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-clean-output-mpi-writer-fail"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 30)
        foreach(_peak_fail_suffix IN LISTS _PEAK_MPI_TUPLE_FAIL_SUFFIXES)
            set_tests_properties(test_mpi_report_bcast_fail_${_peak_fail_suffix}
                PROPERTIES
                    PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-clean-output-mpi-reducer-fail"
                    FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                    TIMEOUT 30)
        endforeach()
        set_tests_properties(test_mpi_finalize_clean_exit_output_mpi_real_finalize_default
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-clean-output-mpi-real-finalize-default"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 30)
        set_tests_properties(test_mpi_finalize_clean_exit_output_mpi_completion_warn
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-clean-output-mpi-completion-warn"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 30)
        set_tests_properties(test_mpi_finalize_clean_exit_output_mpi_real_finalize_explicit
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-clean-output-mpi-real-finalize-explicit"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 30)
        set_tests_properties(test_mpi_finalize_clean_exit_output_mpi_strict_detach
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-clean-output-mpi"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 45)
        set_tests_properties(test_mpi_finalize_target_is_not_self_profiled
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-clean-output-mpi"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}|unexpected stats row"
                TIMEOUT 30)
        set_tests_properties(test_mpi_finalize_clean_exit_output_socket_bad_host
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-clean-output-socket-bad-host"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 15)
        set_tests_properties(test_mpi_finalize_clean_exit_output_socket_token_mismatch
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-clean-output-socket-token-mismatch"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 15)
        set_tests_properties(test_mpi_finalize_clean_exit_output_socket_bad_host_no_fallback
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-clean-output-socket-bad-host-no-fallback"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 15)
        set_tests_properties(test_mpi_finalize_clean_exit_output_socket_token_mismatch_no_fallback
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-clean-output-socket-token-mismatch-no-fallback"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 15)
        set_tests_properties(test_mpi_finalize_clean_exit_output_socket_release_fail
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-clean-output-socket-release-fail"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 35)
        set_tests_properties(test_mpi_finalize_socket_post_work
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-socket-post-work"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 45)
        set_tests_properties(test_mpi_finalize_defer_post_work
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-defer-post-work"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 30)
        set_tests_properties(test_mpi_finalize_defer_socket_post_work
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-defer-socket-post-work"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 45)
        set_tests_properties(
            test_mpi_finalize_clean_exit_output_mpi_reducer_fail
            test_mpi_report_bcast_fail_owner
            test_mpi_report_bcast_fail_validity
            test_mpi_report_bcast_fail_local_rank
            test_mpi_report_bcast_fail_counts
            test_mpi_finalize_clean_exit_output_socket_bad_host
            test_mpi_finalize_clean_exit_output_socket_token_mismatch
            test_mpi_finalize_clean_exit_output_socket_bad_host_no_fallback
            test_mpi_finalize_clean_exit_output_socket_token_mismatch_no_fallback
            test_mpi_finalize_clean_exit_output_socket_release_fail
            test_mpi_finalize_socket_post_work
            test_mpi_finalize_defer_socket_post_work
            PROPERTIES
                RESOURCE_LOCK peak_socket_lifecycle_port)
        set_tests_properties(test_mpi_finalize_then_nonzero_exit
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-nonzero"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 30)
        set_tests_properties(test_mpi_subset_finalize_then_nonzero_exit
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=subset-finalize-nonzero"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 30)
        set_tests_properties(test_mpi_subset_finalize_clean_exit
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=subset-finalize-clean"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 30)
        set_tests_properties(test_mpi_subset_finalize_clean_exit_output_mpi
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=subset-finalize-clean-collective"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 30)
        set_tests_properties(test_mpi_subset_finalize_handoff
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=subset-finalize-handoff"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 15)
        set_tests_properties(test_mpi_finalize_then_nonzero_return
            PROPERTIES
                PASS_REGULAR_EXPRESSION "mpi_lifecycle_check_ok mode=finalize-return-nonzero"
                FAIL_REGULAR_EXPRESSION "${_PEAK_MPI_LIFECYCLE_FATAL_REGEX}"
                TIMEOUT 30)
        if(PEAK_GUM_PEAK_PC_API_AVAILABLE AND TARGET peak_detach_helper)
            set_tests_properties(test_dgemm_mpi_strict
                PROPERTIES
                    PASS_REGULAR_EXPRESSION "cblas_dgemm[*][*]*\\|[ \t]+[1-9][0-9]*\\|"
            )
        endif()
    endif()

    # Add test of heartbeat
    add_subdirectory(heartbeat)
    add_test(NAME test_heartbeat COMMAND ${PROJECT_BINARY_DIR}/test/heartbeat/test_heartbeat)
    if(OpenMP_FOUND)
        set_tests_properties(test_heartbeat
            PROPERTIES
                ENVIRONMENT "OMP_NUM_THREADS=${N_CPU};PEAK_TARGET=main,my_sleep_func;${HEARTBEAT_ON_ENV};${PRELOAD_VAR}"
        )
    else()
        set_tests_properties(test_heartbeat
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=main,my_sleep_func;${HEARTBEAT_ON_ENV};${PRELOAD_VAR}"
        )
    endif()
    set_tests_properties(test_heartbeat
        PROPERTIES
            PASS_REGULAR_EXPRESSION "my_sleep_func\\|"
    )
    add_test(NAME test_heartbeat_create_failure_fail_open
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                --exit-code 0
                --stderr-regex "disabling non-critical profiler subsystem \\(heartbeat thread creation failed\\)"
                --stderr-extra-regex "my_sleep_func\\|[ ]+1001"
                --stderr-count-regex "disabling non-critical profiler subsystem"
                --stderr-count 1
                -- ${PROJECT_BINARY_DIR}/test/heartbeat/test_heartbeat)
    set_tests_properties(test_heartbeat_create_failure_fail_open
        PROPERTIES
            ENVIRONMENT "PEAK_TARGET=main,my_sleep_func;PEAK_HEARTBEAT_INTERVAL=0.1;PEAK_TEST_FAIL_HEARTBEAT_CREATE=1;${PRELOAD_VAR}")
    add_test(NAME test_heartbeat_setup_allocation_failure_fail_open
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                --exit-code 0
                --stderr-regex "disabling non-critical profiler subsystem \\(heartbeat setup allocation failed\\)"
                --stderr-count-regex "disabling non-critical profiler subsystem"
                --stderr-count 1
                -- ${PROJECT_BINARY_DIR}/test/heartbeat/test_heartbeat)
    set_tests_properties(test_heartbeat_setup_allocation_failure_fail_open
        PROPERTIES
            ENVIRONMENT "PEAK_TARGET=main,my_sleep_func;PEAK_HEARTBEAT_INTERVAL=0.1;PEAK_TEST_FAIL_HEARTBEAT_SETUP_ALLOCATION=1;${PRELOAD_VAR}")
    add_test(NAME test_exit_interposer_install_failure_fail_open
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                --exit-code 0
                --stderr-regex "disabling non-critical profiler subsystem \\(exit interposer installation unavailable\\)"
                --stderr-count-regex "disabling non-critical profiler subsystem"
                --stderr-count 1
                -- ${PROJECT_BINARY_DIR}/test/heartbeat/test_heartbeat)
    set_tests_properties(test_exit_interposer_install_failure_fail_open
        PROPERTIES
            ENVIRONMENT "PEAK_TARGET=main,my_sleep_func;PEAK_TEST_FAIL_EXIT_INTERPOSER_INSTALL=1;${PRELOAD_VAR}")
    add_test(NAME test_memory_tracking_setup_failure_fail_open
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                --exit-code 0
                --stderr-regex "disabling non-critical profiler subsystem \\(memory tracking setup failed before installation\\)"
                --stderr-count-regex "disabling non-critical profiler subsystem"
                --stderr-count 1
                -- ${PROJECT_BINARY_DIR}/test/heartbeat/test_heartbeat)
    set_tests_properties(test_memory_tracking_setup_failure_fail_open
        PROPERTIES
            ENVIRONMENT "PEAK_TARGET=main,my_sleep_func;PEAK_MEMORY_PROFILE=1;PEAK_TEST_FAIL_MEMORY_TRACKING_SETUP=1;${PRELOAD_VAR}")
    add_test(NAME test_report_allocation_failure_fail_open
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                --exit-code 0
                --stderr-regex "disabling non-critical profiler subsystem \\(final report snapshot allocation failed\\)"
                --stderr-count-regex "disabling non-critical profiler subsystem"
                --stderr-count 1
                -- ${PROJECT_BINARY_DIR}/test/heartbeat/test_heartbeat)
    set_tests_properties(test_report_allocation_failure_fail_open
        PROPERTIES
            ENVIRONMENT "PEAK_TARGET=main,my_sleep_func;PEAK_TEST_FAIL_REPORT_ALLOCATION=1;${PRELOAD_VAR}")
    add_test(NAME test_report_array_allocation_failures_fail_open
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/test_report_array_failure_modes.py
                --executable $<TARGET_FILE:test_heartbeat>
                --preload ${PROJECT_BINARY_DIR}/src/libpeak.so)
    set_tests_properties(test_report_array_allocation_failures_fail_open
        PROPERTIES
            PASS_REGULAR_EXPRESSION "report_array_failure_modes_ok modes=8")
    add_test(NAME test_exit_interposer_explicit_exit_fails_open
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                --exit-code 37
                --stderr-regex "disabling non-critical profiler subsystem \\(exit interposer installation unavailable\\)"
                --stderr-count-regex "disabling non-critical profiler subsystem"
                --stderr-count 1
                --stdout-regex "(?s)^explicit exit requested\\nexplicit exit atexit marker\\n$"
                -- $<TARGET_FILE:test_explicit_exit>)
    set_tests_properties(test_exit_interposer_explicit_exit_fails_open
        PROPERTIES
            ENVIRONMENT "PEAK_TARGET=main;PEAK_TEST_FAIL_EXIT_INTERPOSER_INSTALL=1;${PRELOAD_VAR}")
    add_test(NAME test_memory_interceptor_unrecoverable_rollback_is_strict
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                --exit-code 128
                --stderr-regex "fatal memory interceptor rollback was not proven safe"
                -- ${PROJECT_BINARY_DIR}/test/heartbeat/test_heartbeat)
    set_tests_properties(test_memory_interceptor_unrecoverable_rollback_is_strict
        PROPERTIES
            ENVIRONMENT "PEAK_TARGET=main,my_sleep_func;PEAK_MEMORY_PROFILE=1;PEAK_TEST_FAIL_MALLOC_REPLACE=free;PEAK_TEST_FAIL_MALLOC_ROLLBACK_FLUSH=1;${PRELOAD_VAR}")
    add_test(NAME test_memory_interceptor_recoverable_rollback_fail_open
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                --exit-code 0
                --stderr-regex "disabling non-critical profiler subsystem \\(memory interceptor installation rolled back safely\\)"
                --stderr-count-regex "disabling non-critical profiler subsystem"
                --stderr-count 1
                -- ${PROJECT_BINARY_DIR}/test/heartbeat/test_heartbeat)
    set_tests_properties(test_memory_interceptor_recoverable_rollback_fail_open
        PROPERTIES
            ENVIRONMENT "PEAK_TARGET=main,my_sleep_func;PEAK_MEMORY_PROFILE=1;PEAK_TEST_FAIL_MALLOC_REPLACE=free;${PRELOAD_VAR}")
    add_test(NAME test_memory_interceptor_standard_replace_fallback
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                --exit-code 0
                --stderr-regex "Memory allocation functions intercepted successfully"
                --stderr-count-regex "disabling non-critical profiler subsystem"
                --stderr-count 0
                -- ${PROJECT_BINARY_DIR}/test/heartbeat/test_heartbeat)
    set_tests_properties(test_memory_interceptor_standard_replace_fallback
        PROPERTIES
            ENVIRONMENT "PEAK_TARGET=main,my_sleep_func;PEAK_MEMORY_PROFILE=1;PEAK_VERBOSITY=info;PEAK_TEST_FORCE_MALLOC_STANDARD_REPLACE=posix_memalign;${PRELOAD_VAR}")
    foreach(peak_rollback_failure_target malloc free)
        add_test(NAME test_memory_interceptor_pre_main_worker_${peak_rollback_failure_target}
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/test/utils/run_expect_exit.py
                    --exit-code 0
                    --stderr-regex "disabling non-critical profiler subsystem \\(memory interceptor installation rolled back safely\\)"
                    --stderr-count-regex "disabling non-critical profiler subsystem"
                    --stderr-count 1
                    --stdout-regex "rollback worker done allocations=[1-9]"
                    -- $<TARGET_FILE:test_malloc_rollback_worker>)
        set_tests_properties(test_memory_interceptor_pre_main_worker_${peak_rollback_failure_target}
            PROPERTIES
                ENVIRONMENT "PEAK_TARGET=main;PEAK_MEMORY_PROFILE=1;PEAK_TEST_FAIL_MALLOC_REPLACE=${peak_rollback_failure_target};PEAK_TEST_MALLOC_ROLLBACK_DELAY_US=50000;${PRELOAD_VAR}")
    endforeach()

    # Add Cuda Test cases
    if(PEAK_CUDA_ENABLED)
        add_subdirectory(cuda)
    endif()

    # Add test of dynamic library intercepting
    if(PEAK_BUILD_DYNAMIC_LIB_TESTS)
        add_subdirectory(dynamic_lib)
    endif()

    # Add test of memory allocation intercepting
    add_subdirectory(memory)
    foreach(memlog_case create sizing mapping overflow capacity stalled stalled-timeout stress no-clobber allocation realloc tid-fork)
        add_test(NAME test_memlog_${memlog_case}
            COMMAND test_memlog_safety ${memlog_case})
        set_tests_properties(test_memlog_${memlog_case}
            PROPERTIES
                WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
                TIMEOUT 10)
    endforeach()
    foreach(allocation_lifetime_case free-reuse realloc-reuse realloc-matrix stress)
        add_test(NAME test_allocation_lifetime_${allocation_lifetime_case}
            COMMAND test_allocation_lifetime ${allocation_lifetime_case})
        set_tests_properties(test_allocation_lifetime_${allocation_lifetime_case}
            PROPERTIES
                WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
                TIMEOUT 30)
    endforeach()
    set_tests_properties(test_memlog_sizing
        PROPERTIES PASS_REGULAR_EXPRESSION "memlog: ftruncate init failed")
    add_test(NAME test_memory COMMAND ${PROJECT_BINARY_DIR}/test/memory/test_memory)
    set_tests_properties(test_memory
        PROPERTIES
            ENVIRONMENT "PEAK_TARGET=performAllocation,performFree;PEAK_ENABLE_CXX_SYMBOL_SCAN=1;PEAK_MEMORY_PROFILE=TRUE;${HEARTBEAT_OFF_ENV};${PRELOAD_VAR}"
    )
    set_tests_properties(test_memory
        PROPERTIES
            PASS_REGULAR_EXPRESSION "performAllocation*\\|[ \t]+[0-9]+\\|.*performAllocation*\\|[ \t]+[0-9]+(\\.[0-9]+)?"
            PASS_REGULAR_EXPRESSION "performFree*\\|[ \t]+[0-9]+\\|.*performFree*\\|[ \t]+[0-9]+(\\.[0-9]+)?"
            PASS_REGULAR_EXPRESSION "Max usage \\(bytes\\):[ \t]*[0-9]+"
    )

endif()
