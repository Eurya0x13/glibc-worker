cmake_minimum_required(VERSION 3.22)
project(GlibcWorkerCore VERSION 0.1 LANGUAGES C)
find_package(Threads REQUIRED)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
add_compile_options(-Wall -Wextra -Werror)
if(ANDROID)
  add_compile_options(-fno-emulated-tls)
endif()
enable_language(ASM)
find_program(GW_ZIG_EXECUTABLE NAMES zig REQUIRED)
if(ANDROID_ABI STREQUAL "arm64-v8a")
  set(core_zig_target aarch64-linux-android.29)
elseif(ANDROID OR ANDROID_ABI)
  message(FATAL_ERROR "Android requires arm64-v8a, got: ${ANDROID_ABI}")
elseif(CMAKE_CROSSCOMPILING)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    set(core_zig_target aarch64-linux-gnu)
  elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64)$")
    set(core_zig_target x86_64-linux-gnu)
  else()
    message(FATAL_ERROR "Unsupported Core target: ${CMAKE_SYSTEM_PROCESSOR}")
  endif()
else()
  set(core_zig_target native)
endif()
set(core_runtime_object "${CMAKE_CURRENT_BINARY_DIR}/core_runtime.o")
set(signal_queue_object "${CMAKE_CURRENT_BINARY_DIR}/signal_queue.o")
set(gnu_owner_archive "${CMAKE_CURRENT_BINARY_DIR}/lib/libglibc_worker_borrowed_owner_gnu.a")
add_custom_command(OUTPUT "${core_runtime_object}" "${gnu_owner_archive}" "${signal_queue_object}"
  COMMAND ${GW_ZIG_EXECUTABLE} build --build-file "${CMAKE_CURRENT_SOURCE_DIR}/build.zig"
    --prefix "${CMAKE_CURRENT_BINARY_DIR}" --cache-dir "${CMAKE_CURRENT_BINARY_DIR}/zig-cache"
    --global-cache-dir "${CMAKE_CURRENT_SOURCE_DIR}/build/zig-global-cache"
    -Dtarget=${core_zig_target} -Dcpu=baseline
  DEPENDS build.zig src/core_runtime.zig src/bootstrap/owner.zig
    src/bootstrap/borrowed_carrier.zig src/bootstrap/loader_plan.zig
    src/bootstrap/loader_backend.h src/bootstrap/loader_elf.zig
    src/bootstrap/loader_stack.zig
    src/domain/context.zig src/domain/signal_contract.zig
    src/domain/nonlocal_state.zig src/domain/nonlocal-state.h
    src/domain/signal_pending.zig src/domain/signal_inbox.zig
    src/domain/signal_target_index.zig src/domain/signal_registry.zig
    src/domain/guest_fd_lease.zig
    src/domain/guest_epoll_registry.zig src/domain/signal_quiescence_state.zig
    src/domain/guest_ready_plan.zig src/domain/guest_ready_plan.h
    src/domain/signal_dispositions.zig src/domain/signal_deferred.zig
    src/domain/signal_actions.zig
    src/domain/borrowed_carrier_owner.zig
  VERBATIM)
add_custom_target(core_zig_artifacts DEPENDS "${core_runtime_object}" "${gnu_owner_archive}"
  "${signal_queue_object}")
set_source_files_properties("${core_runtime_object}" "${signal_queue_object}"
  PROPERTIES GENERATED TRUE EXTERNAL_OBJECT TRUE)
add_library(core STATIC src/bootstrap/loader_image.c src/bootstrap/clone.S
  ${core_runtime_object} src/domain/host-fault-chain.c)
add_dependencies(core core_zig_artifacts)
add_library(domains STATIC src/domain/switch.S src/domain/start.S
  src/domain/signals.c src/domain/signal-entry.S src/domain/signal-router.c
  src/domain/signal-quiescence.c
  src/domain/nonlocal.c src/domain/signal-stack.S
  ${signal_queue_object}
  src/domain/signal-deferred.c src/domain/signal-relay.c
  src/domain/signal-targets.c
  src/domain/signal-actions.c src/domain/signal-execution.c)
add_dependencies(domains core_zig_artifacts)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
  target_sources(domains PRIVATE src/domain/borrowed-platform.c
    src/domain/borrowed-platform-entry.S)
endif()
add_library(glibc_worker::domains ALIAS domains)
target_compile_definitions(domains PRIVATE GW_DOMAIN_CHAIN)
target_include_directories(domains PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/domain>
  $<INSTALL_INTERFACE:include/glibc-worker/core>
  $<INSTALL_INTERFACE:include/glibc-worker/core/internal>
  PRIVATE src/bootstrap)
target_link_libraries(domains PUBLIC core ${CMAKE_DL_LIBS})
set_target_properties(domains PROPERTIES OUTPUT_NAME glibc_worker_domains)
# Explicit bootstrap interposition is separate from the regular SDK target.
add_library(signal_interpose STATIC src/domain/signal-interpose.c
  src/domain/signal-mask-interpose.c src/domain/signal-wait-interpose.c
  src/domain/signal-suspend-interpose.c src/domain/signal-fd-interpose.c
  src/domain/signal-fd-kernel.c src/domain/signal-fd-entry.S
  src/domain/signal-stdio.c src/domain/signal-select.c
  src/domain/signal-user-copy.c src/domain/signal-sleep-interpose.c
  src/domain/guest-fd-host.c src/domain/guest-signalfd.c
  src/domain/guest-ready.c src/domain/guest-epoll.c src/domain/guest-fd-lease.c
  src/domain/signal-mask-wait.S)
add_library(glibc_worker::signal_interpose ALIAS signal_interpose)
if(NOT ANDROID)
  # C forced-unwind cleanup, without publishing a pthread cleanup stack record.
  set_source_files_properties(
    src/domain/signal-select.c src/domain/signal-sleep-interpose.c
    src/domain/guest-fd-host.c
    src/domain/guest-signalfd.c src/domain/guest-ready.c PROPERTIES
    COMPILE_OPTIONS -fexceptions)
endif()
target_link_libraries(signal_interpose PUBLIC domains)
target_include_directories(signal_interpose PRIVATE src/runtime)
# Libc and sanitizer runtimes can already satisfy a libc-named undefined
# symbol. Retain each interposition object through its project-owned entry.
target_link_options(signal_interpose INTERFACE
  -Wl,-u,gw_signal_registration_interpose_anchor
  -Wl,-u,signal_mask_prepare -Wl,-u,signal_wait_prepare
  -Wl,-u,signal_suspend_prepare -Wl,-u,signal_fd_prepare
  -Wl,-u,signal_sleep_prepare
  -Wl,-u,signal_stdio_enable)
set_target_properties(signal_interpose PROPERTIES OUTPUT_NAME glibc_worker_signal_interpose)
# The native Host executable exports these entrypoints to subsequently loaded
# libraries. Other SDK targets remain usable without global interposition.
add_library(signal_bootstrap STATIC src/domain/signal-bootstrap.c)
add_library(glibc_worker::signal_bootstrap ALIAS signal_bootstrap)
target_link_libraries(signal_bootstrap PUBLIC signal_interpose)
target_link_options(signal_bootstrap INTERFACE -Wl,--export-dynamic)
set_target_properties(signal_bootstrap PROPERTIES OUTPUT_NAME glibc_worker_signal_bootstrap)
# Native capture/restore interposition stays opt-in during recovery integration.
add_library(nonlocal_interpose STATIC src/domain/nonlocal-interpose.c
  src/domain/nonlocal-entry.S)
target_link_libraries(nonlocal_interpose PUBLIC domains)
target_link_options(nonlocal_interpose INTERFACE -Wl,-u,longjmp -Wl,-u,setjmp)
set_target_properties(nonlocal_interpose PROPERTIES OUTPUT_NAME glibc_worker_nonlocal_interpose)
add_library(glibc_worker::core ALIAS core)
target_include_directories(core PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/bootstrap>
  $<INSTALL_INTERFACE:include/glibc-worker/core>)
target_link_libraries(core PUBLIC Threads::Threads)
set_target_properties(core PROPERTIES OUTPUT_NAME glibc_worker_core)
include(CTest)
if(BUILD_TESTING)
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  add_executable(borrowed_retire_test tests/borrowed_retire.c)
  target_link_libraries(borrowed_retire_test PRIVATE core)
  target_compile_options(borrowed_retire_test PRIVATE -UNDEBUG)
  add_test(NAME borrowed_retire COMMAND borrowed_retire_test)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(borrowed_tls_snapshot_test tests/borrowed_tls_snapshot.c)
    add_dependencies(borrowed_tls_snapshot_test core_zig_artifacts)
    target_include_directories(borrowed_tls_snapshot_test PRIVATE include)
    target_link_libraries(borrowed_tls_snapshot_test PRIVATE "${gnu_owner_archive}" ${CMAKE_DL_LIBS})
    target_link_options(borrowed_tls_snapshot_test PRIVATE -Wl,--export-dynamic)
    target_compile_options(borrowed_tls_snapshot_test PRIVATE -UNDEBUG)
    add_test(NAME borrowed_tls_snapshot COMMAND borrowed_tls_snapshot_test)
  endif()
  add_executable(signal_contract_test tests/signal_contract.c)
  target_link_libraries(signal_contract_test PRIVATE core)
  # These tests use assertions as executable validation, including Release.
  target_compile_options(signal_contract_test PRIVATE -UNDEBUG)
  add_test(NAME signal_contract COMMAND signal_contract_test)
  add_executable(host_fault_chain_test tests/host_fault_chain.c
    tests/host-fault-chain-probe.S)
  add_library(host_fault_chain_module SHARED tests/host-fault-module.c)
  target_include_directories(host_fault_chain_test PRIVATE src/domain)
  target_link_libraries(host_fault_chain_test PRIVATE core ${CMAKE_DL_LIBS})
  target_compile_options(host_fault_chain_test PRIVATE -UNDEBUG)
  add_test(NAME host_fault_chain COMMAND host_fault_chain_test
    $<TARGET_FILE:host_fault_chain_module>)
  add_test(NAME host_fault_chain_retained COMMAND host_fault_chain_test
    $<TARGET_FILE:host_fault_chain_module> --retained)
  set_tests_properties(host_fault_chain host_fault_chain_retained PROPERTIES TIMEOUT 15)
  add_executable(host_wait_test tests/host_wait.c tests/host-wait-probe.c)
  target_link_libraries(host_wait_test PRIVATE signal_interpose)
  if(ANDROID)
    target_link_libraries(host_wait_test PRIVATE log)
  endif()
  target_compile_options(host_wait_test PRIVATE -UNDEBUG)
  add_test(NAME host_wait COMMAND host_wait_test)
  set_tests_properties(host_wait PROPERTIES TIMEOUT 20)
  add_executable(signal_private_test tests/signal_private.c)
  target_link_libraries(signal_private_test PRIVATE signal_interpose)
  target_compile_options(signal_private_test PRIVATE -UNDEBUG)
  add_test(NAME signal_private COMMAND signal_private_test)
  add_executable(signal_bootstrap_test tests/signal_bootstrap.c)
  target_link_libraries(signal_bootstrap_test PRIVATE signal_bootstrap)
  target_compile_options(signal_bootstrap_test PRIVATE -UNDEBUG)
  add_library(signal_bootstrap_foreign SHARED tests/signal_bootstrap_foreign.c)
  set_target_properties(signal_bootstrap_foreign PROPERTIES OUTPUT_NAME sigchain)
  add_test(NAME signal_bootstrap
    COMMAND signal_bootstrap_test $<TARGET_FILE:signal_bootstrap_foreign>)
  add_executable(carrier_lifecycle_test tests/carrier_lifecycle.c)
  target_link_libraries(carrier_lifecycle_test PRIVATE signal_interpose)
  target_compile_options(carrier_lifecycle_test PRIVATE -UNDEBUG)
  add_test(NAME carrier_lifecycle COMMAND carrier_lifecycle_test)
  add_executable(signal_relay_test tests/signal_relay.c)
  target_link_libraries(signal_relay_test PRIVATE signal_interpose)
  target_link_options(signal_relay_test PRIVATE
    -Wl,--wrap=pthread_create -Wl,--wrap=pthread_join)
  target_compile_options(signal_relay_test PRIVATE -UNDEBUG)
  add_test(NAME signal_relay COMMAND signal_relay_test)
  set_tests_properties(signal_relay PROPERTIES TIMEOUT 15)
  add_executable(signal_stdio_test tests/signal_stdio.c)
  target_link_libraries(signal_stdio_test PRIVATE signal_interpose)
  target_compile_options(signal_stdio_test PRIVATE -UNDEBUG)
  add_test(NAME signal_stdio COMMAND signal_stdio_test)
  set_tests_properties(signal_stdio PROPERTIES TIMEOUT 15)
  add_executable(signal_ordering_test tests/signal_ordering.c)
  target_link_libraries(signal_ordering_test PRIVATE signal_interpose)
  target_compile_options(signal_ordering_test PRIVATE -UNDEBUG)
  add_test(NAME signal_ordering COMMAND signal_ordering_test)
  set_tests_properties(signal_ordering PROPERTIES TIMEOUT 20)
  add_executable(signal_handler_order_test tests/signal_handler_order.c)
  target_link_libraries(signal_handler_order_test PRIVATE signal_interpose)
  target_link_options(signal_handler_order_test PRIVATE -Wl,--export-dynamic)
  target_compile_options(signal_handler_order_test PRIVATE -UNDEBUG)
  add_test(NAME signal_handler_order COMMAND signal_handler_order_test)
  set_tests_properties(signal_handler_order PROPERTIES TIMEOUT 30)
  add_executable(signal_restore_test tests/signal_restore.c)
  target_link_libraries(signal_restore_test PRIVATE signal_interpose)
  target_compile_options(signal_restore_test PRIVATE -UNDEBUG)
  add_test(NAME signal_restore COMMAND signal_restore_test)
  set_tests_properties(signal_restore PROPERTIES TIMEOUT 20)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    add_executable(arm64_platform_signal_test tests/arm64-carrier/platform-signal.c
      tests/arm64-carrier/platform-signal.S)
    target_link_libraries(arm64_platform_signal_test PRIVATE
      signal_interpose nonlocal_interpose)
    target_compile_options(arm64_platform_signal_test PRIVATE -UNDEBUG -ffixed-x18)
    add_test(NAME arm64_platform_signal COMMAND arm64_platform_signal_test)
    set_tests_properties(arm64_platform_signal PROPERTIES TIMEOUT 15)
    add_executable(borrowed_platform_test tests/arm64-carrier/borrowed-platform.c
      tests/arm64-carrier/platform-signal.S)
    target_link_libraries(borrowed_platform_test PRIVATE domains)
    target_compile_options(borrowed_platform_test PRIVATE -UNDEBUG -ffixed-x18)
    add_test(NAME borrowed_platform COMMAND borrowed_platform_test)
    set_tests_properties(borrowed_platform PROPERTIES TIMEOUT 15)
  endif()
  add_executable(signal_pending_test tests/signal_pending.c)
  target_link_libraries(signal_pending_test PRIVATE domains)
  target_compile_options(signal_pending_test PRIVATE -UNDEBUG)
  add_test(NAME signal_pending COMMAND signal_pending_test)
  add_executable(signal_inbox_test tests/signal_inbox.c)
  target_link_libraries(signal_inbox_test PRIVATE domains)
  target_compile_options(signal_inbox_test PRIVATE -UNDEBUG)
  add_test(NAME signal_inbox COMMAND signal_inbox_test)
  add_executable(signal_targets_test tests/signal_targets.c)
  target_link_libraries(signal_targets_test PRIVATE domains)
  target_compile_options(signal_targets_test PRIVATE -UNDEBUG)
  add_test(NAME signal_targets COMMAND signal_targets_test)
  add_executable(signal_actions_test tests/signal_actions.c)
  target_link_libraries(signal_actions_test PRIVATE domains)
  target_compile_options(signal_actions_test PRIVATE -UNDEBUG)
  add_test(NAME signal_actions COMMAND signal_actions_test)
  add_executable(guest_fd_leases_test tests/native/guest_fd_leases.c
    src/domain/guest-fd-lease.c)
  target_include_directories(guest_fd_leases_test PRIVATE src/runtime)
  target_link_libraries(guest_fd_leases_test PRIVATE domains)
  target_compile_definitions(guest_fd_leases_test PRIVATE GW_BORROWED_CARRIER)
  target_compile_options(guest_fd_leases_test PRIVATE -UNDEBUG)
  target_link_options(guest_fd_leases_test PRIVATE
    -Wl,--wrap=mmap -Wl,--wrap=munmap)
  add_test(NAME guest_fd_leases COMMAND guest_fd_leases_test)
  set_tests_properties(guest_fd_leases PROPERTIES TIMEOUT 10)
  add_executable(guest_epoll_registry_test tests/native/guest_epoll_registry.c
    src/domain/guest-epoll.c)
  target_include_directories(guest_epoll_registry_test PRIVATE src/runtime)
  target_link_libraries(guest_epoll_registry_test PRIVATE domains)
  target_compile_options(guest_epoll_registry_test PRIVATE -UNDEBUG)
  target_link_options(guest_epoll_registry_test PRIVATE -Wl,--wrap=mmap)
  add_test(NAME guest_epoll_registry COMMAND guest_epoll_registry_test)
  set_tests_properties(guest_epoll_registry PROPERTIES TIMEOUT 10)
  set_tests_properties(signal_actions PROPERTIES TIMEOUT 20)
  set_tests_properties(signal_targets PROPERTIES TIMEOUT 20)
  set_tests_properties(signal_inbox PROPERTIES TIMEOUT 20)
  add_executable(signal_deferred_test tests/signal_deferred.c)
  target_link_libraries(signal_deferred_test PRIVATE domains)
  target_compile_options(signal_deferred_test PRIVATE -UNDEBUG)
  add_test(NAME signal_deferred COMMAND signal_deferred_test)
  set_tests_properties(signal_deferred PROPERTIES TIMEOUT 10)
  add_executable(signal_waiting_test tests/signal_waiting.c)
  target_link_libraries(signal_waiting_test PRIVATE signal_interpose)
  target_link_options(signal_waiting_test PRIVATE -Wl,--export-dynamic)
  target_compile_options(signal_waiting_test PRIVATE -UNDEBUG)
  add_test(NAME signal_waiting COMMAND signal_waiting_test)
  add_test(NAME signal_waiting_native COMMAND signal_waiting_test --native)
  set_tests_properties(signal_waiting signal_waiting_native PROPERTIES TIMEOUT 10)
  add_executable(signal_sleep_control tests/signal_sleep_control.c)
  target_link_libraries(signal_sleep_control PRIVATE Threads::Threads)
  target_compile_options(signal_sleep_control PRIVATE -UNDEBUG)
  add_test(NAME signal_sleep_control COMMAND signal_sleep_control)
  set_tests_properties(signal_sleep_control PROPERTIES TIMEOUT 15)
  add_executable(signal_sleep_test tests/signal_sleep_control.c)
  target_link_libraries(signal_sleep_test PRIVATE signal_interpose)
  target_compile_definitions(signal_sleep_test PRIVATE GW_ROUTED_SLEEP)
  target_compile_options(signal_sleep_test PRIVATE -UNDEBUG)
  add_test(NAME signal_sleep COMMAND signal_sleep_test)
  set_tests_properties(signal_sleep PROPERTIES TIMEOUT 15)
  add_executable(signal_sleep_lifecycle_test tests/signal_sleep_lifecycle.c)
  target_link_libraries(signal_sleep_lifecycle_test PRIVATE signal_interpose)
  target_compile_options(signal_sleep_lifecycle_test PRIVATE -UNDEBUG)
  add_test(NAME signal_sleep_lifecycle COMMAND signal_sleep_lifecycle_test)
  set_tests_properties(signal_sleep_lifecycle PROPERTIES TIMEOUT 15)
  add_executable(guest_poll_plan_test tests/native/guest_poll_plan.c)
  target_include_directories(guest_poll_plan_test PRIVATE src/runtime)
  target_link_libraries(guest_poll_plan_test PRIVATE signal_interpose)
  target_compile_options(guest_poll_plan_test PRIVATE -UNDEBUG)
  add_test(NAME guest_poll_plan COMMAND guest_poll_plan_test)
  set_tests_properties(guest_poll_plan PROPERTIES TIMEOUT 10)
  add_executable(guest_poll_copy_test tests/native/guest_poll_copy.c)
  target_link_libraries(guest_poll_copy_test PRIVATE signal_interpose)
  target_compile_options(guest_poll_copy_test PRIVATE -UNDEBUG)
  add_test(NAME guest_poll_copy COMMAND guest_poll_copy_test)
  add_executable(signal_fd_test tests/signal_fd.c)
  add_library(signal_close_backend SHARED tests/signal_close_backend.c)
  target_link_libraries(signal_close_backend PRIVATE ${CMAKE_DL_LIBS})
  add_dependencies(signal_fd_test signal_close_backend)
  target_link_libraries(signal_fd_test PRIVATE signal_interpose nonlocal_interpose)
  target_link_options(signal_fd_test PRIVATE -Wl,--export-dynamic)
  target_compile_options(signal_fd_test PRIVATE -UNDEBUG)
  add_test(NAME signal_fd COMMAND signal_fd_test)
  add_test(NAME signal_fd_native_close COMMAND ${CMAKE_COMMAND} -E env
    "LD_PRELOAD=$<TARGET_FILE:signal_close_backend>"
    $<TARGET_FILE:signal_fd_test> --native-close-window)
  set_tests_properties(signal_fd signal_fd_native_close PROPERTIES TIMEOUT 15)
  add_executable(signal_fd_lifecycle_test tests/signal_fd_lifecycle.c)
  target_link_libraries(signal_fd_lifecycle_test PRIVATE signal_interpose)
  target_link_options(signal_fd_lifecycle_test PRIVATE -Wl,--export-dynamic)
  target_compile_options(signal_fd_lifecycle_test PRIVATE -UNDEBUG)
  add_test(NAME signal_fd_lifecycle COMMAND signal_fd_lifecycle_test)
  set_tests_properties(signal_fd_lifecycle PROPERTIES TIMEOUT 15)
  add_executable(signal_delivery_test tests/signal_delivery.c)
  target_link_libraries(signal_delivery_test PRIVATE signal_interpose)
  target_compile_options(signal_delivery_test PRIVATE -UNDEBUG)
  add_test(NAME signal_delivery COMMAND signal_delivery_test)
  set_tests_properties(signal_delivery PROPERTIES TIMEOUT 15)
  add_executable(signal_restart_test tests/signal_restart.c)
  target_link_libraries(signal_restart_test PRIVATE signal_interpose)
  target_compile_options(signal_restart_test PRIVATE -UNDEBUG)
  add_test(NAME signal_restart COMMAND signal_restart_test)
  set_tests_properties(signal_restart PROPERTIES TIMEOUT 20)
  add_executable(signal_reclaim_ordinary_test tests/signal_reclaim_ordinary.c)
  target_link_libraries(signal_reclaim_ordinary_test PRIVATE signal_interpose)
  target_link_options(signal_reclaim_ordinary_test PRIVATE -Wl,--export-dynamic)
  target_compile_options(signal_reclaim_ordinary_test PRIVATE -UNDEBUG)
  add_test(NAME signal_reclaim_ordinary COMMAND signal_reclaim_ordinary_test)
  set_tests_properties(signal_reclaim_ordinary PROPERTIES TIMEOUT 15)
  add_executable(signal_consume_test tests/signal_consume.c)
  target_link_libraries(signal_consume_test PRIVATE signal_interpose nonlocal_interpose)
  target_link_options(signal_consume_test PRIVATE -Wl,--export-dynamic)
  target_compile_options(signal_consume_test PRIVATE -UNDEBUG)
  add_test(NAME signal_consume COMMAND signal_consume_test)
  set_tests_properties(signal_consume PROPERTIES TIMEOUT 20)
  add_executable(signal_aliases_test tests/signal_aliases.c)
  target_link_libraries(signal_aliases_test PRIVATE signal_interpose)
  target_link_options(signal_aliases_test PRIVATE -Wl,--export-dynamic)
  target_compile_options(signal_aliases_test PRIVATE -UNDEBUG)
  add_test(NAME signal_aliases COMMAND signal_aliases_test)
  foreach(probe wait_events rpc_handoff ready_poll runtime_patches audit_boundaries mutex_contract nonlocal)
    add_test(NAME ${probe} COMMAND ${Python3_EXECUTABLE}
             ${CMAKE_CURRENT_SOURCE_DIR}/tests/${probe}.py)
    # Concurrent build trees must not relink probes another CTest is running.
    set_tests_properties(${probe} PROPERTIES
      ENVIRONMENT "GW_TEST_WORK=${CMAKE_CURRENT_BINARY_DIR}/test-work")
  endforeach()
endif()

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/glibc-worker/core)
install(FILES src/bootstrap/loader_image.h src/bootstrap/raw_syscall.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/glibc-worker/core)
install(DIRECTORY src/domain/ DESTINATION
        ${CMAKE_INSTALL_INCLUDEDIR}/glibc-worker/core/internal
        FILES_MATCHING PATTERN "*.h")
install(FILES src/domain/signal-stack.S src/domain/signal-targets.c
        src/domain/signal-actions.c src/domain/signal-execution-guest.c
        src/domain/signal-execution.c
        src/domain/signal-consuming.c src/domain/signal-user-copy.c
        src/domain/guest-signal-io.c src/domain/guest-signal-dispatch.c
        src/domain/guest-descriptor-syscall.c src/domain/borrowed-signal-frame.c
        src/domain/borrowed-signal-broker.c src/domain/borrowed-recovery.c
        src/domain/guest-signalfd.c src/runtime/signalfd-hook.h
        src/domain/job-control.h
        src/domain/guest-ready.c src/domain/guest-epoll.c
        src/domain/guest-fd-lease.c
        src/runtime/signal-consume-hook.h src/runtime/thread-create.h
        src/runtime/context-events.h
        src/domain/start.S DESTINATION
        ${CMAKE_INSTALL_INCLUDEDIR}/glibc-worker/core/internal)
install(TARGETS core domains signal_interpose signal_bootstrap nonlocal_interpose EXPORT GlibcWorkerCoreTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(FILES "${gnu_owner_archive}" DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(FILES "${signal_queue_object}"
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/glibc-worker/core/internal)
install(EXPORT GlibcWorkerCoreTargets NAMESPACE glibc_worker::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/GlibcWorkerCore)
configure_package_config_file(cmake/GlibcWorkerCoreConfig.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/GlibcWorkerCoreConfig.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/GlibcWorkerCore)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/GlibcWorkerCoreConfig.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/GlibcWorkerCore)
