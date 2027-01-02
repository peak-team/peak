set_source_files_properties(${PROJECT_SOURCE_DIR}/src/filesystem_stat_guard.c PROPERTIES COMPILE_OPTIONS "-fexceptions")

add_executable(test_detach_controller
  test_detach_controller.c
  ${PROJECT_SOURCE_DIR}/src/detach_controller.c
  ${PROJECT_SOURCE_DIR}/src/filesystem_stat_guard.c
  ${PROJECT_SOURCE_DIR}/src/signal_policy.c
  ${PROJECT_SOURCE_DIR}/src/unsafe_gum_prologue.c
  ${PROJECT_SOURCE_DIR}/src/exec_raw_syscall.c
  $<TARGET_OBJECTS:utils_c>
)
add_executable(test_detach_fake_helper test_detach_fake_helper.c)
add_executable(test_detach_shutdown_preload test_detach_shutdown_preload.c)
if(PEAK_GUM_PEAK_PC_API_AVAILABLE AND PEAK_DETACH_HELPER_SUPPORTED)
  add_executable(test_detach_listener_shutdown
    test_detach_listener_shutdown.c
    ${PROJECT_SOURCE_DIR}/src/general_listener.c
    ${PROJECT_SOURCE_DIR}/src/general_listener/attach_policy.c
    ${PROJECT_SOURCE_DIR}/src/general_listener/target_resolver.c
    ${PROJECT_SOURCE_DIR}/src/general_listener/exec_checkpoint_writer.c
    ${PROJECT_SOURCE_DIR}/src/general_listener/output_identity.c
    ${PROJECT_SOURCE_DIR}/src/general_listener/report_formatter.c
    ${PROJECT_SOURCE_DIR}/src/general_listener/report_maxima.c
    ${PROJECT_SOURCE_DIR}/src/general_listener/report_model.c
    ${PROJECT_SOURCE_DIR}/src/general_listener/report_snapshot.c
    ${PROJECT_SOURCE_DIR}/src/general_listener/runtime_config.c
    ${PROJECT_SOURCE_DIR}/src/general_listener/socket_report_transport.c
    ${PROJECT_SOURCE_DIR}/src/jit_provider.c
    ${PROJECT_SOURCE_DIR}/src/unsafe_gum_prologue.c
    ${PROJECT_SOURCE_DIR}/src/pthread_listener.c
    ${PROJECT_SOURCE_DIR}/src/pthread_slot_registry.c
    ${PROJECT_SOURCE_DIR}/src/detach_controller.c
    ${PROJECT_SOURCE_DIR}/src/filesystem_stat_guard.c
    ${PROJECT_SOURCE_DIR}/src/signal_policy.c
    ${PROJECT_SOURCE_DIR}/src/exec_raw_syscall.c
    $<TARGET_OBJECTS:utils_c>
    $<TARGET_OBJECTS:utils_cxx>
  )
  if(PEAK_ENABLE_MPI AND MPI_FOUND)
    target_sources(test_detach_listener_shutdown PRIVATE
      ${PROJECT_SOURCE_DIR}/src/general_listener/mpi_report_transport.c)
  endif()
endif()

if(PEAK_EXEC_RAW_SYSCALL_SUPPORTED)
  target_sources(test_detach_controller PRIVATE
    ${PROJECT_SOURCE_DIR}/src/exec_raw_syscall_trampoline.S)
  if(TARGET test_detach_listener_shutdown)
    target_sources(test_detach_listener_shutdown PRIVATE
      ${PROJECT_SOURCE_DIR}/src/exec_raw_syscall_trampoline.S)
  endif()
endif()
if(CMAKE_SYSTEM_NAME MATCHES "Linux" AND
   CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
  target_sources(test_detach_controller PRIVATE
    ${PROJECT_SOURCE_DIR}/cmake/peak-gum/peak_aarch64_raw_syscall.S)
  if(TARGET test_detach_listener_shutdown)
    target_sources(test_detach_listener_shutdown PRIVATE
      ${PROJECT_SOURCE_DIR}/cmake/peak-gum/peak_aarch64_raw_syscall.S)
  endif()
endif()

target_include_directories(test_detach_fake_helper
  PRIVATE
    ${PROJECT_SOURCE_DIR}/include
)

target_include_directories(test_detach_controller
  PRIVATE
    ${PROJECT_SOURCE_DIR}/include
    ${FRIDA_GUM_INCLUDE_DIRS}
)

if(PEAK_GUM_PEAK_PC_API_AVAILABLE AND PEAK_DETACH_HELPER_SUPPORTED)
  target_compile_definitions(test_detach_controller PRIVATE
    PEAK_HAVE_GUM_PEAK_PC_API=1
    PEAK_ENABLE_TEST_HOOKS=1
    PEAK_DETACH_CONTROLLER_TEST_REFRESH_HELPER_ENV=1)
endif()
target_compile_definitions(test_detach_controller PRIVATE
  PEAK_EXEC_RAW_SYSCALL_STANDALONE=1)
if(TARGET test_detach_listener_shutdown)
  target_include_directories(test_detach_listener_shutdown
    PRIVATE
      ${PROJECT_SOURCE_DIR}/include
      ${FRIDA_GUM_INCLUDE_DIRS}
  )
  target_compile_definitions(test_detach_listener_shutdown
    PRIVATE
      PEAK_HAVE_GUM_PEAK_PC_API=1
      PEAK_ENABLE_TEST_HOOKS=1
      PEAK_DETACH_CONTROLLER_TEST_REFRESH_HELPER_ENV=1
      PEAK_EXEC_RAW_SYSCALL_STANDALONE=1)
endif()
if(CMAKE_SYSTEM_NAME MATCHES "Linux")
  target_link_options(test_detach_shutdown_preload PRIVATE -Wl,--export-dynamic)
endif()

target_link_libraries(test_detach_controller
  PRIVATE
    ${FRIDA_GUM_LIBRARIES}
    Threads::Threads
    ${DL_LIBRARY}
    ${RT_LIBRARY}
    ${RESOLV_LIBRARY}
    ${M_LIBRARY}
)
if(TARGET test_detach_listener_shutdown)
  target_link_libraries(test_detach_listener_shutdown
    PRIVATE
      ${FRIDA_GUM_LIBRARIES}
      Threads::Threads
      ${DL_LIBRARY}
      ${RT_LIBRARY}
      ${RESOLV_LIBRARY}
      ${M_LIBRARY}
      ${LIBIBERTY_LIB}
  )
  if(PEAK_ENABLE_MPI AND MPI_FOUND)
    target_link_libraries(test_detach_listener_shutdown
      PRIVATE
        MPI::MPI_C
    )
  endif()
  target_link_options(test_detach_listener_shutdown PRIVATE -Wl,--export-dynamic)
endif()

if(TARGET peak_detach_helper)
  add_custom_command(TARGET test_detach_controller POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:peak_detach_helper>
            $<TARGET_FILE_DIR:test_detach_controller>/peak_detach_helper
  )
endif()

add_test(NAME test_detach_controller_strict_mode
  COMMAND test_detach_controller strict
)
set_tests_properties(test_detach_controller_strict_mode
  PROPERTIES
    ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_HELPER=/no/such/peak_detach_helper"
)

add_test(NAME test_detach_controller_helper_mode
  COMMAND test_detach_controller strict
)
set_tests_properties(test_detach_controller_helper_mode
  PROPERTIES
    ENVIRONMENT "PEAK_SAFE_DETACH_MODE=helper;PEAK_DETACH_HELPER=/no/such/peak_detach_helper"
)

add_test(NAME test_detach_controller_signal_reserve_early_never
  COMMAND test_detach_controller signal-reserve-early-never
)
set_tests_properties(test_detach_controller_signal_reserve_early_never
  PROPERTIES
    ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=auto;PEAK_SIGNAL_RESERVE_EARLY=never;PEAK_DETACH_HELPER=/no/such/peak_detach_helper"
)

add_test(NAME test_detach_controller_signal_reserve_helper_auto
  COMMAND test_detach_controller signal-reserve-helper-auto
)
set_tests_properties(test_detach_controller_signal_reserve_helper_auto
  PROPERTIES
    ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_SIGNAL=auto;PEAK_DETACH_HELPER=/no/such/peak_detach_helper"
)

if(PEAK_GUM_PEAK_PC_API_AVAILABLE AND PEAK_DETACH_HELPER_SUPPORTED)
  target_link_options(test_detach_controller PRIVATE
    "LINKER:--wrap=pthread_mutex_lock" "LINKER:--wrap=opendir"
    "LINKER:--wrap=_exit")
  add_test(NAME test_detach_controller_signal_reserve_fork_child
    COMMAND test_detach_controller signal-reserve-fork-child)
  set_tests_properties(test_detach_controller_signal_reserve_fork_child
    PROPERTIES
      TIMEOUT 15
      ENVIRONMENT "PEAK_TARGET=peak_probe;PEAK_DETACH_SIGNAL=auto;PEAK_SIGNAL_RESERVE_EARLY=always")
endif()

add_test(NAME test_detach_controller_require_env
  COMMAND test_detach_controller strict
)
set_tests_properties(test_detach_controller_require_env
  PROPERTIES
    ENVIRONMENT "PEAK_REQUIRE_SAFE_DETACH=1;PEAK_DETACH_HELPER=/no/such/peak_detach_helper"
)


if(PEAK_GUM_PEAK_PC_API_AVAILABLE AND TARGET peak_detach_helper)
  add_test(NAME test_detach_controller_strict_helper_empty
    COMMAND test_detach_controller strict-helper-empty
  )
  set_tests_properties(test_detach_controller_strict_helper_empty
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_HELPER=$<TARGET_FILE:peak_detach_helper>"
      SKIP_RETURN_CODE 77
  )

  add_test(NAME test_detach_controller_cached_helper_configuration
    COMMAND test_detach_controller cached-helper-configuration
  )
  set_tests_properties(test_detach_controller_cached_helper_configuration
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:peak_detach_helper>"
      SKIP_RETURN_CODE 77
  )

  add_test(NAME test_detach_controller_strict_helper_default_lookup
    COMMAND test_detach_controller strict-helper-empty
  )
  set_tests_properties(test_detach_controller_strict_helper_default_lookup
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER="
      SKIP_RETURN_CODE 77
  )

  add_test(NAME test_detach_controller_auto_unavailable_signal_explicit_helper
    COMMAND test_detach_controller strict-helper-empty)
  set_tests_properties(test_detach_controller_auto_unavailable_signal_explicit_helper
    PROPERTIES
      ENVIRONMENT "PEAK_DETACH_BACKEND=auto;PEAK_DETACH_HELPER=$<TARGET_FILE:peak_detach_helper>;PEAK_DETACH_SIGNAL=invalid;PEAK_TEST_PTRACE_SCOPE=0"
      SKIP_RETURN_CODE 77)

  add_test(NAME test_detach_controller_strict_helper_stale_caller
    COMMAND test_detach_controller strict-helper-stale-caller
  )
  set_tests_properties(test_detach_controller_strict_helper_stale_caller
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_HELPER=$<TARGET_FILE:peak_detach_helper>"
      SKIP_RETURN_CODE 77
  )

  add_test(NAME test_detach_controller_signal_backend_empty
    COMMAND test_detach_controller strict-helper-empty
  )
  set_tests_properties(test_detach_controller_signal_backend_empty
    PROPERTIES
      ENVIRONMENT "PEAK_TARGET=strict_helper_target;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_HELPER=/no/such/peak_detach_helper"
  )

  add_test(NAME test_detach_controller_signal_backend_stale_caller
    COMMAND test_detach_controller strict-helper-stale-caller
  )
  set_tests_properties(test_detach_controller_signal_backend_stale_caller
    PROPERTIES
      ENVIRONMENT "PEAK_TARGET=strict_helper_target;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_HELPER=/no/such/peak_detach_helper"
  )

  add_test(NAME test_detach_controller_signal_backend_blocked_thread
    COMMAND test_detach_controller signal-backend-blocked-thread
  )
  set_tests_properties(test_detach_controller_signal_backend_blocked_thread
    PROPERTIES
      ENVIRONMENT "PEAK_TARGET=strict_helper_target;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_HELPER=/no/such/peak_detach_helper"
      TIMEOUT 15
  )

  add_test(NAME test_detach_controller_signal_event_futex
    COMMAND test_detach_controller signal-event-futex
  )
  set_tests_properties(test_detach_controller_signal_event_futex
    PROPERTIES
      TIMEOUT 5
      PASS_REGULAR_EXPRESSION "signal_event_futex_ok"
  )

  add_test(NAME test_detach_controller_signal_backend_missing_thread_gate
    COMMAND test_detach_controller signal-backend-missing-thread-gate
  )
  set_tests_properties(test_detach_controller_signal_backend_missing_thread_gate
    PROPERTIES
      ENVIRONMENT "PEAK_TARGET=strict_helper_target;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_HELPER=/no/such/peak_detach_helper"
  )

  add_test(NAME test_detach_controller_helper_backend_missing_thread_gate
    COMMAND test_detach_controller helper-backend-missing-thread-gate
  )
  set_tests_properties(test_detach_controller_helper_backend_missing_thread_gate
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:peak_detach_helper>"
      SKIP_RETURN_CODE 77
  )
endif()

if(PEAK_GUM_PEAK_PC_API_AVAILABLE AND PEAK_DETACH_HELPER_SUPPORTED)
  add_test(NAME test_detach_controller_accounting_snapshot_contention
    COMMAND test_detach_controller accounting-snapshot-contention)
  set_tests_properties(test_detach_controller_accounting_snapshot_contention
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict")

  add_test(NAME test_detach_controller_accounting_snapshot_concurrent
    COMMAND test_detach_controller accounting-snapshot-concurrent)
  set_tests_properties(test_detach_controller_accounting_snapshot_concurrent
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict"
      TIMEOUT 10)

  add_test(NAME test_signal_memory_vma_writer
    COMMAND test_detach_controller signal-memory-writer)
  set_tests_properties(test_signal_memory_vma_writer PROPERTIES TIMEOUT 10 SKIP_RETURN_CODE 77)
  add_test(NAME test_signal_memory_partial_fatal
    COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/check_signal_writer_fatal.py
      $<TARGET_FILE:test_detach_controller> partial)
  set_tests_properties(test_signal_memory_partial_fatal PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)
  add_test(NAME test_fatal_release_preserves_stderr
    COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/check_signal_writer_fatal.py
      $<TARGET_FILE:test_detach_controller> stderr)
  set_tests_properties(test_fatal_release_preserves_stderr PROPERTIES TIMEOUT 30)

  function(add_fatal_safe_detach_test test_name test_arg fake_scenario)
    add_test(NAME ${test_name}
      COMMAND ${CMAKE_COMMAND}
              -DTEST_EXECUTABLE=$<TARGET_FILE:test_detach_controller>
              -DTEST_ARG=${test_arg}
              -DHELPER_EXECUTABLE=$<TARGET_FILE:test_detach_fake_helper>
              -DFAKE_SCENARIO=${fake_scenario}
              ${ARGN}
              -P ${CMAKE_CURRENT_SOURCE_DIR}/assert_fatal_failure.cmake)
  endfunction()

  add_test(NAME test_detach_controller_batch_guards
    COMMAND test_detach_controller batch-guards)
  set_tests_properties(test_detach_controller_batch_guards
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>"
      SKIP_RETURN_CODE 77)

  add_test(NAME test_detach_controller_fake_helper_trace_disabled_stop_window
    COMMAND test_detach_controller fake-helper-trace-disabled-stop-window)
  set_tests_properties(test_detach_controller_fake_helper_trace_disabled_stop_window
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=success-zero"
      SKIP_RETURN_CODE 77)

  add_test(NAME test_detach_controller_fake_helper_gum_pc_on_enter
    COMMAND test_detach_controller fake-helper-gum-pc-corridor)
  set_tests_properties(test_detach_controller_fake_helper_gum_pc_on_enter
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_CONTROLLER_GUM_PC_CASE=on-enter"
      SKIP_RETURN_CODE 77)

  foreach(_gum_pc_case IN ITEMS on-enter-plus-one on-leave on-invoke enter-thunk)
    add_test(NAME test_detach_controller_fake_helper_gum_pc_${_gum_pc_case}
      COMMAND test_detach_controller fake-helper-gum-pc-corridor)
    set_tests_properties(test_detach_controller_fake_helper_gum_pc_${_gum_pc_case}
      PROPERTIES
        ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_CONTROLLER_GUM_PC_CASE=${_gum_pc_case}"
        SKIP_RETURN_CODE 77)
  endforeach()

  foreach(_detach_patch_pc_case IN ITEMS patch-entry patch-entry-plus-one)
    add_test(NAME test_detach_controller_fake_helper_detach_${_detach_patch_pc_case}
      COMMAND test_detach_controller fake-helper-gum-pc-corridor)
    set_tests_properties(test_detach_controller_fake_helper_detach_${_detach_patch_pc_case}
      PROPERTIES
        ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_CONTROLLER_GUM_PC_CASE=${_detach_patch_pc_case}"
        SKIP_RETURN_CODE 77)
  endforeach()

  foreach(_shutdown_pc_case IN ITEMS on-invoke patch-entry-plus-one)
    add_test(NAME test_detach_controller_fake_helper_shutdown_${_shutdown_pc_case}
      COMMAND test_detach_controller fake-helper-gum-pc-corridor)
    set_tests_properties(test_detach_controller_fake_helper_shutdown_${_shutdown_pc_case}
      PROPERTIES
        ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_CONTROLLER_GUM_PC_CASE=${_shutdown_pc_case};FAKE_DETACH_CONTROLLER_GUM_PC_OPERATION=shutdown"
        SKIP_RETURN_CODE 77)
  endforeach()


  foreach(_reattach_patch_pc_case IN ITEMS entry entry-plus-one)
    add_test(NAME test_detach_controller_fake_helper_reattach_patch_${_reattach_patch_pc_case}
      COMMAND test_detach_controller fake-helper-reattach-patch-entry)
    set_tests_properties(test_detach_controller_fake_helper_reattach_patch_${_reattach_patch_pc_case}
      PROPERTIES
        ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_CONTROLLER_REATTACH_PATCH_PC_CASE=${_reattach_patch_pc_case}"
        SKIP_RETURN_CODE 77)
  endforeach()

  foreach(_auto_fallback_scenario IN ITEMS stop-permission stop-timeout stop-unsupported)
    add_test(NAME test_detach_controller_fake_helper_auto_fallback_${_auto_fallback_scenario}
      COMMAND test_detach_controller fake-helper-auto-fallback)
    set_tests_properties(test_detach_controller_fake_helper_auto_fallback_${_auto_fallback_scenario}
      PROPERTIES
        ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=auto;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=${_auto_fallback_scenario};FAKE_DETACH_HELPER_LOG=${PROJECT_BINARY_DIR}/test/detach_controller/auto-fallback-${_auto_fallback_scenario}.log"
        SKIP_RETURN_CODE 77)
  endforeach()

  add_fatal_safe_detach_test(
    test_detach_controller_fake_helper_auto_stop_missing_response_fatal
    fake-helper-fail-closed
    stop-missing-response
    -DDETACH_BACKEND=auto
    -DEXPECTED_FATAL_DETAIL=stop.response.failure)

  add_test(NAME test_detach_controller_auto_missing_helper_falls_back_signal
    COMMAND test_detach_controller fake-helper-auto-fallback)
  set_tests_properties(test_detach_controller_auto_missing_helper_falls_back_signal
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=auto;PEAK_DETACH_HELPER=/no/such/peak_detach_helper;FAKE_DETACH_HELPER_SCENARIO=stop-permission"
      SKIP_RETURN_CODE 77)

  add_test(NAME test_detach_controller_auto_ptrace_scope_uses_signal
    COMMAND test_detach_controller fake-helper-auto-fallback)
  set_tests_properties(test_detach_controller_auto_ptrace_scope_uses_signal
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=auto;PEAK_VERBOSITY=info;PEAK_TEST_PTRACE_SCOPE=2;PEAK_DETACH_HELPER=/no/such/peak_detach_helper;FAKE_DETACH_HELPER_SCENARIO=stop-permission"
      PASS_REGULAR_EXPRESSION "auto safe detach using signal backend because ptrace_scope=2"
      SKIP_RETURN_CODE 77)

  add_test(NAME test_detach_controller_cached_auto_backend_configuration
    COMMAND test_detach_controller cached-auto-backend-configuration)
  set_tests_properties(test_detach_controller_cached_auto_backend_configuration
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=auto;PEAK_VERBOSITY=info;PEAK_TEST_PTRACE_SCOPE=2;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=stop-permission;FAKE_DETACH_HELPER_LOG=${PROJECT_BINARY_DIR}/test/detach_controller/cached-auto-backend.log"
      PASS_REGULAR_EXPRESSION "auto safe detach using signal backend because ptrace_scope=2"
      SKIP_RETURN_CODE 77)

  add_test(NAME test_detach_controller_auto_mpi_uses_signal
    COMMAND test_detach_controller fake-helper-auto-mpi)
  set_tests_properties(test_detach_controller_auto_mpi_uses_signal
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=auto;PEAK_VERBOSITY=info;PEAK_TEST_PTRACE_SCOPE=0;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=stop-permission;FAKE_DETACH_HELPER_LOG=${PROJECT_BINARY_DIR}/test/detach_controller/auto-mpi-helper.log"
      PASS_REGULAR_EXPRESSION "auto safe detach using signal backend because MPI runtime is present"
      SKIP_RETURN_CODE 77)

  function(add_fork_backend_test test_case backend scenario)
    add_test(NAME test_detach_controller_fork_backend_${test_case}
      COMMAND test_detach_controller fork-backend-${scenario})
    set_tests_properties(test_detach_controller_fork_backend_${test_case}
      PROPERTIES
        ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=${backend};PEAK_TEST_PTRACE_SCOPE=0;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=success-zero"
        TIMEOUT 15)
  endfunction()
  add_fork_backend_test(auto_mpi auto mpi-signal)
  add_fork_backend_test(signal_mpi signal mpi-signal)
  add_fork_backend_test(helper_mpi helper mpi-helper)
  add_fork_backend_test(auto_non_mpi auto non-mpi-helper)

  foreach(_fake_scenario IN ITEMS stop-permission stop-timeout stop-timeout-delayed bad-snapshot duplicate-snapshot blocked-pc)
    add_test(NAME test_detach_controller_fake_helper_${_fake_scenario}
      COMMAND test_detach_controller fake-helper-fail-closed)
    set_tests_properties(test_detach_controller_fake_helper_${_fake_scenario}
      PROPERTIES
        ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=${_fake_scenario}")
  endforeach()

  add_fatal_safe_detach_test(
    test_detach_controller_fake_helper_stop-snapshot-deadline
    strict-helper-empty
    stop-snapshot-deadline
    -DEXPECTED_FATAL_DETAIL=stop.snapshot.failure:.timeout
    -DEXPECTED_EXIT_CODE=128)
  set_tests_properties(test_detach_controller_fake_helper_stop-snapshot-deadline
    PROPERTIES
      TIMEOUT 25)

  add_fatal_safe_detach_test(
    test_detach_controller_fake_helper_stop-release-failed
    fake-helper-fail-closed
    stop-release-failed
    -DEXPECTED_FATAL_DETAIL=stop.cleanup.failure)
  set_tests_properties(test_detach_controller_fake_helper_stop-release-failed
    PROPERTIES
      LABELS "strict-detach-fatal")

  add_test(NAME test_detach_controller_fake_helper_evacuate-error
    COMMAND test_detach_controller fake-helper-fail-closed)
  set_tests_properties(test_detach_controller_fake_helper_evacuate-error
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=evacuate-error")

  foreach(scenario evacuate-protocol-error evacuate-unknown-status)
    add_fatal_safe_detach_test(
      test_detach_controller_fake_helper_${scenario}
      fake-helper-fail-closed
      ${scenario}
      -DEXPECTED_FATAL_DETAIL=evacuate.cleanup.unproven)
  endforeach()

  add_fatal_safe_detach_test(
    test_detach_controller_fake_helper_evacuate-release-failed
    fake-helper-fail-closed
    evacuate-release-failed
    -DEXPECTED_FATAL_DETAIL=stop.cleanup.failure)

  add_fatal_safe_detach_test(
    test_detach_controller_fake_helper_resume-release-failed
    strict-helper-empty
    resume-release-failed
    -DEXPECTED_FATAL_DETAIL=stop.cleanup.failure)

  add_test(NAME test_detach_controller_fake_helper_shutdown_sequence
    COMMAND test_detach_controller fake-helper-shutdown-sequence)
  set_tests_properties(test_detach_controller_fake_helper_shutdown_sequence
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>")

  add_test(NAME test_detach_controller_fake_helper_batch_attach
    COMMAND test_detach_controller fake-helper-batch-attach)
  set_tests_properties(test_detach_controller_fake_helper_batch_attach
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=success-zero")

  if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
    add_test(NAME test_detach_controller_fake_helper_arm64_attach_plan
      COMMAND test_detach_controller fake-helper-arm64-attach-plan)
    set_tests_properties(test_detach_controller_fake_helper_arm64_attach_plan
      PROPERTIES
        ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>")
  endif()

  add_test(NAME test_detach_controller_fake_helper_batch_detach
    COMMAND test_detach_controller fake-helper-batch-detach)
  set_tests_properties(test_detach_controller_fake_helper_batch_detach
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=success-zero")

  foreach(_auto_fallback_scenario IN ITEMS stop-permission stop-timeout stop-unsupported)
    add_test(NAME test_detach_controller_fake_helper_batch_auto_fallback_${_auto_fallback_scenario}
      COMMAND test_detach_controller fake-helper-batch-detach)
    set_tests_properties(test_detach_controller_fake_helper_batch_auto_fallback_${_auto_fallback_scenario}
      PROPERTIES
        ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=auto;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=${_auto_fallback_scenario}"
        SKIP_RETURN_CODE 77)
  endforeach()

  add_test(NAME test_detach_controller_fake_helper_batch_auto_missing_helper_falls_back_signal
    COMMAND test_detach_controller fake-helper-batch-detach)
  set_tests_properties(test_detach_controller_fake_helper_batch_auto_missing_helper_falls_back_signal
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=auto;PEAK_DETACH_HELPER=/no/such/peak_detach_helper;FAKE_DETACH_HELPER_SCENARIO=stop-permission"
      SKIP_RETURN_CODE 77)

  add_fatal_safe_detach_test(
    test_detach_controller_fake_helper_batch_detach_resume-release-failed
    fake-helper-batch-detach
    resume-release-failed
    -DEXPECTED_FATAL_DETAIL=stop.cleanup.failure)

  add_test(NAME test_detach_controller_fake_helper_batch_abort_rollback
    COMMAND test_detach_controller fake-helper-batch-abort-rollback)
  set_tests_properties(test_detach_controller_fake_helper_batch_abort_rollback
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=evacuate-error")

  add_test(NAME test_detach_controller_fake_helper_batch_mixed
    COMMAND test_detach_controller fake-helper-batch-mixed)
  set_tests_properties(test_detach_controller_fake_helper_batch_mixed
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=blocked-pc")

  add_test(NAME test_detach_controller_fake_helper_batch_missing_gum_snapshot
    COMMAND test_detach_controller fake-helper-batch-missing-gum-snapshot)
  set_tests_properties(test_detach_controller_fake_helper_batch_missing_gum_snapshot
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=success-zero")

  add_test(NAME test_detach_controller_fake_helper_listener_canonical_address
    COMMAND test_detach_controller fake-helper-listener-canonical-address)
  set_tests_properties(test_detach_controller_fake_helper_listener_canonical_address
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=success-zero")

  add_test(NAME test_detach_controller_fake_helper_listener_ambiguous_address
    COMMAND test_detach_controller fake-helper-listener-ambiguous-address)
  set_tests_properties(test_detach_controller_fake_helper_listener_ambiguous_address
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=success-zero")

  add_test(NAME test_detach_controller_fake_helper_batch_canonical_duplicate
    COMMAND test_detach_controller fake-helper-batch-canonical-duplicate)
  set_tests_properties(test_detach_controller_fake_helper_batch_canonical_duplicate
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=success-zero")

  add_test(NAME test_detach_controller_fake_helper_batch_reattach
    COMMAND test_detach_controller fake-helper-batch-reattach)
  set_tests_properties(test_detach_controller_fake_helper_batch_reattach
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=success-zero")

  add_fatal_safe_detach_test(
    test_detach_controller_fake_helper_batch_reattach_resume-release-failed
    fake-helper-batch-reattach
    resume-release-failed
    -DFAIL_RESUME_INDEX=2
    -DEXPECTED_FATAL_DETAIL=stop.cleanup.failure)

  add_test(NAME test_detach_controller_general_listener_shutdown_prepare_fail_closed
    COMMAND test_detach_listener_shutdown general-listener-shutdown-prepare-fail-closed)
  set_tests_properties(test_detach_controller_general_listener_shutdown_prepare_fail_closed
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=success-zero"
      PASS_REGULAR_EXPRESSION "general-listener-shutdown-prepare-fail-closed-ok")

  add_test(NAME test_detach_controller_general_listener_idle_shutdown_io_fail_closed
    COMMAND test_detach_listener_shutdown general-listener-idle-shutdown-io-fail-closed)
  set_tests_properties(test_detach_controller_general_listener_idle_shutdown_io_fail_closed
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;FAKE_DETACH_HELPER_SCENARIO=shutdown-missing-response"
      PASS_REGULAR_EXPRESSION "general-listener-idle-shutdown-io-fail-closed-ok")

  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
     CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64|aarch64|arm64|ARM64)$")
    add_test(NAME test_fork_budget_reserve COMMAND test_detach_listener_shutdown fork-budget)
  endif()

  add_test(NAME test_detach_controller_general_listener_final_freeze_after_controller_stop
    COMMAND test_detach_listener_shutdown general-listener-final-freeze-after-controller-stop)
  set_tests_properties(test_detach_controller_general_listener_final_freeze_after_controller_stop
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;PEAK_VERBOSITY=info"
      PASS_REGULAR_EXPRESSION "general-listener-final-freeze-after-controller-stop-ok"
      SKIP_RETURN_CODE 77)

  add_test(NAME test_detach_controller_general_listener_invalid_accounting_baseline_report
    COMMAND test_detach_listener_shutdown general-listener-invalid-accounting-baseline-report)
  set_tests_properties(test_detach_controller_general_listener_invalid_accounting_baseline_report
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>;PEAK_VERBOSITY=info"
      PASS_REGULAR_EXPRESSION "general-listener-invalid-accounting-baseline-report-ok"
      SKIP_RETURN_CODE 77)

  add_test(NAME test_detach_controller_general_listener_rank_local_mpi_text_default
    COMMAND test_detach_listener_shutdown general-listener-rank-local-mpi-text-default)
  set_tests_properties(test_detach_controller_general_listener_rank_local_mpi_text_default
    PROPERTIES
      ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict;PEAK_DETACH_BACKEND=helper;PEAK_DETACH_HELPER=$<TARGET_FILE:test_detach_fake_helper>"
      PASS_REGULAR_EXPRESSION "general-listener-rank-local-mpi-text-default-ok"
      SKIP_RETURN_CODE 77)

  add_test(NAME test_detach_controller_general_listener_uint64_saturation
    COMMAND test_detach_listener_shutdown general-listener-uint64-saturation)
  set_tests_properties(test_detach_controller_general_listener_uint64_saturation
    PROPERTIES
      PASS_REGULAR_EXPRESSION "general-listener-uint64-saturation-ok")

  add_test(NAME test_detach_controller_general_listener_detach_count_latch_state_gate
    COMMAND test_detach_listener_shutdown
            general-listener-detach-count-latch-state-gate)
  set_tests_properties(
    test_detach_controller_general_listener_detach_count_latch_state_gate
    PROPERTIES
      PASS_REGULAR_EXPRESSION
        "general-listener-detach-count-latch-state-gate-ok")

  add_test(NAME test_detach_controller_general_listener_call_count_modular_aggregation
    COMMAND test_detach_listener_shutdown
            general-listener-call-count-modular-aggregation)
  set_tests_properties(
    test_detach_controller_general_listener_call_count_modular_aggregation
    PROPERTIES
      PASS_REGULAR_EXPRESSION
        "general-listener-call-count-modular-aggregation-ok")

  add_test(NAME test_detach_controller_general_listener_mapping_lifecycle
    COMMAND test_detach_listener_shutdown general-listener-mapping-lifecycle)
  set_tests_properties(test_detach_controller_general_listener_mapping_lifecycle
    PROPERTIES
      PASS_REGULAR_EXPRESSION "general-listener-mapping-lifecycle-ok")

  add_test(NAME test_detach_controller_general_listener_slurm_host_parser
    COMMAND test_detach_listener_shutdown general-listener-slurm-host-parser)
  set_tests_properties(test_detach_controller_general_listener_slurm_host_parser
    PROPERTIES
      PASS_REGULAR_EXPRESSION "general-listener-slurm-host-parser-(ok|skipped)")

  add_test(NAME test_detach_controller_preload_idle_shutdown_io_fail_closed
    COMMAND ${CMAKE_COMMAND}
            -DTEST_EXECUTABLE=$<TARGET_FILE:test_detach_shutdown_preload>
            -DPEAK_LIBRARY=$<TARGET_FILE:peak>
            -DHELPER_EXECUTABLE=$<TARGET_FILE:test_detach_fake_helper>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/assert_preload_shutdown_fail_closed.cmake)
endif()

add_test(NAME test_detach_controller_invalid_request
  COMMAND test_detach_controller invalid
)
set_tests_properties(test_detach_controller_invalid_request
  PROPERTIES
    ENVIRONMENT "PEAK_SAFE_DETACH_MODE=strict"
)

# Real signal delivery with a deterministic contamination between mask preflight
# and the first owned stop send. The same fixture also checks clean physical IO.
if(CMAKE_SYSTEM_NAME MATCHES "Linux" AND
   PEAK_GUM_PEAK_PC_API_AVAILABLE AND PEAK_DETACH_HELPER_SUPPORTED)
  target_link_options(test_detach_controller PRIVATE
    -Wl,--wrap=peak_signal_policy_send_thread_signal
    -Wl,--wrap=fopen,--wrap=snprintf,--wrap=malloc,--wrap=calloc,--wrap=free)
  foreach(preflight_case scalar batch active_cookie clean_scalar clean_batch clean_migration clean_recycled_signal clean_parked_scalar clean_parked_batch)
    set(preflight_env
      "PEAK_TARGET=strict_helper_target;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_HELPER=/no/such/peak_detach_helper")
    if(preflight_case MATCHES "batch")
      list(APPEND preflight_env "PEAK_TEST_PREFLIGHT_BATCH=1")
    endif()
    if(preflight_case STREQUAL "active_cookie")
      list(APPEND preflight_env "PEAK_TEST_PREFLIGHT_ACTIVE_COOKIE=1")
    endif()
    if(preflight_case MATCHES "clean")
      list(APPEND preflight_env "PEAK_TEST_PREFLIGHT_CLEAN=1")
    endif()
    if(preflight_case MATCHES "parked")
      list(APPEND preflight_env "PEAK_TEST_PREFLIGHT_PARKED_ALLOC=1")
    endif()
    if(preflight_case STREQUAL "clean_migration")
      list(APPEND preflight_env "PEAK_TEST_PREFLIGHT_MIGRATION=1")
    elseif(preflight_case STREQUAL "clean_recycled_signal")
      list(APPEND preflight_env "PEAK_TEST_PREFLIGHT_RECYCLED_SIGNAL=1")
    endif()
    add_test(NAME test_detach_controller_signal_preflight_${preflight_case}
      COMMAND test_detach_controller signal-preflight-contamination)
    set_tests_properties(test_detach_controller_signal_preflight_${preflight_case}
      PROPERTIES ENVIRONMENT "${preflight_env}" TIMEOUT 10)
  endforeach()
endif()

if(CMAKE_SYSTEM_NAME MATCHES "Linux" AND
   PEAK_GUM_PEAK_PC_API_AVAILABLE AND PEAK_DETACH_HELPER_SUPPORTED)
  foreach(recovery_case scalar batch consumed_replay no_debt_handoff debt_handoff reap_live exited_target exited_handoff)
    set(recovery_env "PEAK_TARGET=strict_helper_target;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_HELPER=/no/such/peak_detach_helper")
    if(recovery_case STREQUAL "batch")
      list(APPEND recovery_env "PEAK_TEST_SUPPORTED_BATCH=1")
    endif()
    if(recovery_case STREQUAL "consumed_replay")
      list(APPEND recovery_env "PEAK_TEST_SUPPORTED_REPLAY=1")
    endif()
    if(recovery_case STREQUAL "no_debt_handoff")
      list(APPEND recovery_env "PEAK_TEST_SUPPORTED_NO_DEBT_HANDOFF=1")
    endif()
    if(recovery_case STREQUAL "reap_live")
      list(APPEND recovery_env "PEAK_TEST_SUPPORTED_REAP_LIVE=1")
    endif()
    if(recovery_case MATCHES "^(debt|exited)_handoff$")
      list(APPEND recovery_env "PEAK_TEST_SUPPORTED_DEBT_HANDOFF=1")
    endif()
    if(recovery_case MATCHES "^exited_")
      list(APPEND recovery_env "PEAK_TEST_SUPPORTED_EXITED_TARGET=1")
    endif()
    add_test(NAME test_detach_controller_supported_owned_recovery_${recovery_case}
      COMMAND test_detach_controller supported-handler-owned-recovery)
    set_tests_properties(test_detach_controller_supported_owned_recovery_${recovery_case}
      PROPERTIES ENVIRONMENT "${recovery_env}" TIMEOUT 20)
  endforeach()
endif()

if(CMAKE_SYSTEM_NAME MATCHES "Linux" AND
   PEAK_GUM_PEAK_PC_API_AVAILABLE AND PEAK_DETACH_HELPER_SUPPORTED)
  foreach(receipt_case capacity failed_send)
    set(receipt_env "PEAK_TARGET=strict_helper_target;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_HELPER=/no/such/peak_detach_helper")
    if(receipt_case STREQUAL "failed_send")
      list(APPEND receipt_env "PEAK_TEST_RECEIPT_FAILED_SEND=1")
    endif()
    add_test(NAME test_detach_controller_signal_receipt_control_${receipt_case}
      COMMAND test_detach_controller signal-receipt-control)
    set_tests_properties(test_detach_controller_signal_receipt_control_${receipt_case}
      PROPERTIES ENVIRONMENT "${receipt_env}" TIMEOUT 10)
  endforeach()
endif()

if(CMAKE_SYSTEM_NAME MATCHES "Linux" AND
   PEAK_GUM_PEAK_PC_API_AVAILABLE AND PEAK_DETACH_HELPER_SUPPORTED)
  foreach(identity_state published sent)
    add_test(NAME test_detach_controller_signal_receipt_identity_pending_${identity_state}
      COMMAND test_detach_controller signal-receipt-control)
    set_tests_properties(test_detach_controller_signal_receipt_identity_pending_${identity_state}
      PROPERTIES
        ENVIRONMENT "PEAK_TARGET=strict_helper_target;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_HELPER=/no/such/peak_detach_helper;PEAK_TEST_RECEIPT_DUPLICATE_STATE=${identity_state}"
        TIMEOUT 5)
  endforeach()
endif()

if(CMAKE_SYSTEM_NAME MATCHES "Linux" AND
   PEAK_GUM_PEAK_PC_API_AVAILABLE AND PEAK_DETACH_HELPER_SUPPORTED)
  foreach(slot_phase before_pin after_pin)
    add_test(NAME test_detach_controller_active_slot_reuse_${slot_phase}
      COMMAND test_detach_controller active-slot-reader-reuse)
    set_tests_properties(test_detach_controller_active_slot_reuse_${slot_phase}
      PROPERTIES
        ENVIRONMENT "PEAK_TARGET=strict_helper_target;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_HELPER=/no/such/peak_detach_helper;PEAK_TEST_SLOT_PHASE=${slot_phase}"
        TIMEOUT 20)
  endforeach()
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
  add_executable(test_signal_nonrt_reentry
    test_signal_nonrt_reentry.c ${PROJECT_SOURCE_DIR}/src/signal_policy.c
    ${PROJECT_SOURCE_DIR}/src/exec_raw_syscall_trampoline.S)
  target_include_directories(test_signal_nonrt_reentry PRIVATE ${PROJECT_SOURCE_DIR}/include)
  target_link_options(test_signal_nonrt_reentry PRIVATE -Wl,--wrap=pthread_mutex_lock)
  target_link_libraries(test_signal_nonrt_reentry PRIVATE Threads::Threads ${DL_LIBRARY} ${RT_LIBRARY})
  add_test(NAME test_signal_nonrt_reentry COMMAND test_signal_nonrt_reentry)
  set_tests_properties(test_signal_nonrt_reentry PROPERTIES TIMEOUT 5 ENVIRONMENT "PEAK_DETACH_SIGNAL=auto")
  add_executable(test_signal_nonrt_event_reentry
    test_signal_nonrt_event_reentry.c ${PROJECT_SOURCE_DIR}/src/signal_policy.c
    ${PROJECT_SOURCE_DIR}/src/exec_raw_syscall_trampoline.S)
  target_include_directories(test_signal_nonrt_event_reentry PRIVATE ${PROJECT_SOURCE_DIR}/include)
  target_link_options(test_signal_nonrt_event_reentry PRIVATE -Wl,--wrap=pthread_mutex_lock)
  target_link_libraries(test_signal_nonrt_event_reentry PRIVATE Threads::Threads ${DL_LIBRARY} ${RT_LIBRARY})
  add_test(NAME test_signal_nonrt_event_reentry COMMAND test_signal_nonrt_event_reentry)
  set_tests_properties(test_signal_nonrt_event_reentry PROPERTIES TIMEOUT 5 ENVIRONMENT "PEAK_DETACH_SIGNAL=auto")
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
   CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64|aarch64|arm64|ARM64)$")
  add_executable(test_signal_null_mask_reentry
    test_signal_null_mask_reentry.c ${PROJECT_SOURCE_DIR}/src/signal_policy.c
    ${PROJECT_SOURCE_DIR}/src/exec_raw_syscall_trampoline.S)
  target_include_directories(test_signal_null_mask_reentry PRIVATE ${PROJECT_SOURCE_DIR}/include)
  target_link_options(test_signal_null_mask_reentry PRIVATE -Wl,--wrap=pthread_mutex_lock)
  target_link_libraries(test_signal_null_mask_reentry PRIVATE Threads::Threads ${DL_LIBRARY} ${RT_LIBRARY})
  add_test(NAME test_signal_null_mask_reentry COMMAND test_signal_null_mask_reentry)
  set_tests_properties(test_signal_null_mask_reentry PROPERTIES TIMEOUT 5 ENVIRONMENT "PEAK_DETACH_SIGNAL=auto")
endif()

# Genuine receipt-backed owned frames, with a separate unowned SI_QUEUE packet
# at the contamination boundary. No old reusable-slot ownership test seeding.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
   CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$" AND
   PEAK_GUM_PEAK_PC_API_AVAILABLE AND PEAK_DETACH_HELPER_SUPPORTED)
  get_target_property(_forward_sources test_detach_controller SOURCES)
  list(REMOVE_ITEM _forward_sources test_detach_controller.c)
  add_executable(test_signal_forward_effect test_signal_forward_effect.c ${_forward_sources})
  target_include_directories(test_signal_forward_effect PRIVATE
    $<TARGET_PROPERTY:test_detach_controller,INCLUDE_DIRECTORIES>)
  target_compile_definitions(test_signal_forward_effect PRIVATE
    $<TARGET_PROPERTY:test_detach_controller,COMPILE_DEFINITIONS>)
  target_compile_options(test_signal_forward_effect PRIVATE
    $<TARGET_PROPERTY:test_detach_controller,COMPILE_OPTIONS>)
  target_link_options(test_signal_forward_effect PRIVATE
    $<TARGET_PROPERTY:test_detach_controller,LINK_OPTIONS>)
  target_link_libraries(test_signal_forward_effect PRIVATE
    $<TARGET_PROPERTY:test_detach_controller,LINK_LIBRARIES>)
  foreach(forward_case recoverable pc-positive temp-positive)
    foreach(forward_batch scalar batch)
      set(forward_env "PEAK_TARGET=strict_helper_target;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal;PEAK_DETACH_HELPER=/no/such/peak_detach_helper")
      if(forward_batch STREQUAL "batch")
        list(APPEND forward_env "PEAK_TEST_FORWARD_BATCH=1")
      endif()
      add_test(NAME test_signal_forward_${forward_case}_${forward_batch}
        COMMAND test_signal_forward_effect ${forward_case})
      set_tests_properties(test_signal_forward_${forward_case}_${forward_batch}
        PROPERTIES ENVIRONMENT "${forward_env}" TIMEOUT 15)
    endforeach()
  endforeach()
  foreach(forward_case before after permission pc-fatal temp-fatal temp-error temp-multi-fatal)
    foreach(forward_batch scalar batch)
      set(forward_env "PEAK_TARGET=strict_helper_target")
      if(forward_batch STREQUAL "batch")
        list(APPEND forward_env "PEAK_TEST_FORWARD_BATCH=1")
      endif()
      set(forward_detail signal.contamination.after.forward.effect)
      set(forward_witness1 "forward-fixture actual_owned_send=1")
      set(forward_witness2 "forward-fixture before_effect_boundary=1")
      set(forward_witness3 "forward-fixture actual_unowned_packet=1")
      set(forward_witness4 "fatal safe-detach helper failure")
      if(forward_case STREQUAL "after")
        set(forward_witness2 "forward-fixture action=2 actual_effect_observed=1")
      elseif(forward_case STREQUAL "permission")
        set(forward_witness2 "forward-fixture permission_granted_without_code_effect=1")
      elseif(forward_case STREQUAL "pc-fatal")
        set(forward_witness2 "forward-fixture action=1 actual_effect_observed=1")
      elseif(forward_case STREQUAL "temp-fatal")
        set(forward_witness2 "forward-fixture action=3 actual_effect_observed=1")
      endif()
      if(forward_case STREQUAL "temp-error")
        set(forward_detail signal.breakpoint.install)
        set(forward_witness2 "forward-fixture actual_trap_before_RX_failure=1")
        set(forward_witness3 "")
      elseif(forward_case STREQUAL "temp-multi-fatal")
        set(forward_detail signal.evacuation.incomplete.after.forward.effect)
        list(APPEND forward_env "PEAK_TEST_MULTI_TEMP_FAILURE=1")
        set(forward_witness2 "forward-fixture action=3 actual_effect_observed=1")
        set(forward_witness3 "forward-fixture actual_exit_byte_restored=1")
      endif()
      add_test(NAME test_signal_forward_${forward_case}_${forward_batch}
        COMMAND ${CMAKE_COMMAND}
          -DTEST_EXECUTABLE=$<TARGET_FILE:test_signal_forward_effect>
          -DTEST_ARG=${forward_case}
          -DHELPER_EXECUTABLE=$<TARGET_FILE:test_detach_fake_helper>
          -DFAKE_SCENARIO=success-zero -DDETACH_BACKEND=signal
          -DEXPECTED_EXIT_CODE=128 -DEXPECTED_FATAL_DETAIL=${forward_detail}
          "-DEXPECTED_WITNESS_1=${forward_witness1}"
          "-DEXPECTED_WITNESS_2=${forward_witness2}"
          "-DEXPECTED_WITNESS_3=${forward_witness3}"
          "-DEXPECTED_WITNESS_4=${forward_witness4}"
          -P ${CMAKE_CURRENT_SOURCE_DIR}/assert_fatal_failure.cmake)
      set_tests_properties(test_signal_forward_${forward_case}_${forward_batch}
        PROPERTIES ENVIRONMENT "${forward_env}" TIMEOUT 15)
    endforeach()
  endforeach()
endif()


# Kernel delivery and the real receipt-backed STOP/evacuation path without a
# separate Gum hook or synthetic receipt/slot.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
   CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64|aarch64|arm64|ARM64)$" AND
   PEAK_GUM_PEAK_PC_API_AVAILABLE AND PEAK_DETACH_HELPER_SUPPORTED)
  get_target_property(_stop_window_sources test_detach_controller SOURCES)
  list(REMOVE_ITEM _stop_window_sources test_detach_controller.c)
  add_executable(test_signal_stop_window test_signal_stop_window.c ${_stop_window_sources})
  target_include_directories(test_signal_stop_window PRIVATE
    $<TARGET_PROPERTY:test_detach_controller,INCLUDE_DIRECTORIES>)
  target_compile_definitions(test_signal_stop_window PRIVATE
    $<TARGET_PROPERTY:test_detach_controller,COMPILE_DEFINITIONS>)
  target_compile_options(test_signal_stop_window PRIVATE
    $<TARGET_PROPERTY:test_detach_controller,COMPILE_OPTIONS>)
  target_link_libraries(test_signal_stop_window PRIVATE
    $<TARGET_PROPERTY:test_detach_controller,LINK_LIBRARIES>)
  foreach(stop_case normal evacuate foreign-trap blocked-trap cancel mask-denied-initial mask-denied-late
                    mask-requires-readback trap-onstack trap-reset trap-ignore)
    add_test(NAME test_signal_stop_window_${stop_case}
      COMMAND test_signal_stop_window ${stop_case})
    set_tests_properties(test_signal_stop_window_${stop_case} PROPERTIES
      ENVIRONMENT "PEAK_TARGET=strict_helper_target;PEAK_SAFE_DETACH_MODE=signal;PEAK_DETACH_BACKEND=signal"
      TIMEOUT 20)
  endforeach()
endif()
