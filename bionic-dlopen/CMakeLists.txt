cmake_minimum_required(VERSION 3.22)
project(GlibcWorkerDlopen VERSION 0.1 LANGUAGES C)
find_package(Threads REQUIRED)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
add_compile_options(-Wall -Wextra -Werror)
if(ANDROID)
  add_compile_options(-fno-emulated-tls)
endif()
find_package(GlibcWorkerCore CONFIG REQUIRED)
find_program(GW_ZIG_EXECUTABLE NAMES zig REQUIRED)
if(ANDROID)
  if(ANDROID_ABI STREQUAL "arm64-v8a")
    set(route_zig_target aarch64-linux-android.29)
  elseif(ANDROID_ABI STREQUAL "x86_64")
    set(route_zig_target x86_64-linux-android.29)
  else()
    message(FATAL_ERROR "Unsupported bionic-dlopen ABI: ${ANDROID_ABI}")
  endif()
elseif(CMAKE_CROSSCOMPILING)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    set(route_zig_target aarch64-linux-gnu)
  elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64)$")
    set(route_zig_target x86_64-linux-gnu)
  else()
    message(FATAL_ERROR "Unsupported bionic-dlopen target: ${CMAKE_SYSTEM_PROCESSOR}")
  endif()
else()
  set(route_zig_target native)
endif()
set(route_object "${CMAKE_CURRENT_BINARY_DIR}/elf_route.o")
add_custom_command(OUTPUT "${route_object}"
  COMMAND ${GW_ZIG_EXECUTABLE} build --build-file "${CMAKE_CURRENT_SOURCE_DIR}/build.zig"
    --prefix "${CMAKE_CURRENT_BINARY_DIR}" --cache-dir "${CMAKE_CURRENT_BINARY_DIR}/zig-cache"
    --global-cache-dir "${CMAKE_CURRENT_SOURCE_DIR}/build/zig-global-cache"
    -Dtarget=${route_zig_target} -Dcpu=baseline
  DEPENDS build.zig src/dlopen_host.zig src/elf_route.zig src/module_registry.zig
    src/backend_lifecycle.zig src/backend_lifecycle.h
  VERBATIM)
set_source_files_properties("${route_object}" PROPERTIES GENERATED TRUE EXTERNAL_OBJECT TRUE)
add_custom_target(dlopen_route DEPENDS "${route_object}")
add_library(dlopen_objects OBJECT src/loader.c src/elf_file.c)
target_include_directories(dlopen_objects PUBLIC include)
target_link_libraries(dlopen_objects PUBLIC glibc_worker::core)
add_library(dlopen SHARED $<TARGET_OBJECTS:dlopen_objects> "${route_object}")
add_library(dlopen_static STATIC $<TARGET_OBJECTS:dlopen_objects> "${route_object}")
foreach(target dlopen dlopen_static)
  add_dependencies(${target} dlopen_route)
  target_include_directories(${target} PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include/glibc-worker/bionic-dlopen>)
  target_link_libraries(${target} PUBLIC glibc_worker::core)
  set_target_properties(${target} PROPERTIES OUTPUT_NAME gw_dlopen)
endforeach()
include(CTest)
if(BUILD_TESTING)
  add_executable(loader_contract tests/loader_contract.c)
  target_link_libraries(loader_contract PRIVATE dlopen)
  target_compile_options(loader_contract PRIVATE -UNDEBUG)
  add_test(NAME loader_contract COMMAND loader_contract)

  # The entry imports only the helper, whose own libm dependency has the
  # target platform's real SONAME and symbol versions.
  add_library(route_helper SHARED tests/route/helper.c)
  target_link_options(route_helper PRIVATE -nostdlib LINKER:--as-needed LINKER:-z,defs)
  target_link_libraries(route_helper PRIVATE m)
  add_library(route_entry SHARED tests/route/entry.c)
  target_link_options(route_entry PRIVATE -nostdlib LINKER:--as-needed LINKER:-z,defs)
  target_link_libraries(route_entry PRIVATE route_helper)
  add_dependencies(loader_contract route_entry)
  if(ANDROID)
    set(route_platform bionic)
  else()
    set(route_platform gnu)
  endif()
  add_test(NAME indirect_dependency_route COMMAND loader_contract ${route_platform}
    $<TARGET_FILE:route_entry> $<TARGET_FILE:route_helper>)

  set(GW_ROUTE_TEST_LOADER "" CACHE FILEPATH "GNU ld.so for the Linux dual-libc route regression")
  if(GW_ROUTE_TEST_LOADER AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    get_filename_component(route_runtime "${GW_ROUTE_TEST_LOADER}" DIRECTORY)
    add_executable(route_runtime_guest tests/route/runtime_guest.c)
    target_link_libraries(route_runtime_guest PRIVATE glibc_worker::core ${CMAKE_DL_LIBS})
    add_executable(route_runtime_host tests/route/runtime_host.c)
    target_link_libraries(route_runtime_host PRIVATE dlopen glibc_worker::domains ${CMAKE_DL_LIBS})
    foreach(target route_runtime_guest route_runtime_host)
      target_compile_options(${target} PRIVATE -UNDEBUG)
    endforeach()
    add_dependencies(route_runtime_host route_runtime_guest route_entry)
    add_test(NAME explicit_guest_dependency_runtime COMMAND route_runtime_host
      "${GW_ROUTE_TEST_LOADER}" "${route_runtime}:$<TARGET_FILE_DIR:route_helper>"
      $<TARGET_FILE:route_runtime_guest> $<TARGET_FILE:route_entry> $<TARGET_FILE:route_helper>
      "${route_runtime}/libm.so.6" "${route_runtime}/libc.so.6")
    set_tests_properties(explicit_guest_dependency_runtime PROPERTIES TIMEOUT 15 SKIP_RETURN_CODE 77)
  endif()

  add_executable(execution_scopes tests/execution_scopes.c)
  target_link_libraries(execution_scopes PRIVATE dlopen)
  target_compile_options(execution_scopes PRIVATE -UNDEBUG)
  add_test(NAME execution_scopes COMMAND execution_scopes)
  set_tests_properties(execution_scopes PROPERTIES TIMEOUT 15)
  add_executable(close_waits tests/close_waits.c)
  target_link_libraries(close_waits PRIVATE dlopen)
  target_compile_options(close_waits PRIVATE -UNDEBUG)
  add_test(NAME close_waits COMMAND close_waits)
  set_tests_properties(close_waits PROPERTIES TIMEOUT 15)
  add_executable(loader_quarantine tests/loader_quarantine.c)
  target_link_libraries(loader_quarantine PRIVATE dlopen)
  target_compile_options(loader_quarantine PRIVATE -UNDEBUG)
  foreach(phase RANGE 0 4)
    add_test(NAME quarantine_${phase} COMMAND loader_quarantine ${phase})
    set_tests_properties(quarantine_${phase} PROPERTIES TIMEOUT 15)
  endforeach()
endif()

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/glibc-worker/bionic-dlopen)
install(TARGETS dlopen dlopen_static EXPORT GlibcWorkerDlopenTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(EXPORT GlibcWorkerDlopenTargets NAMESPACE glibc_worker::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/GlibcWorkerDlopen)
configure_package_config_file(cmake/GlibcWorkerDlopenConfig.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/GlibcWorkerDlopenConfig.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/GlibcWorkerDlopen)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/GlibcWorkerDlopenConfig.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/GlibcWorkerDlopen)
