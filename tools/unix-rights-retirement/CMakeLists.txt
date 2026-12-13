cmake_minimum_required(VERSION 3.24)
project(gesher_unix_rights_retirement LANGUAGES C CXX ASM)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
if(WIN32)
  get_filename_component(GESHER_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
  set(AOSP_DIR "${GESHER_ROOT}/third_party/aosp" CACHE PATH "Pinned component AOSP inputs")
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  set(CMAKE_CXX_STANDARD 20)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
  add_compile_definitions(
    GESHER USE_MINGW WIN32_LEAN_AND_MEAN NOMINMAX NOGDI _USE_MATH_DEFINES
    __STDC_FORMAT_MACROS __STDC_CONSTANT_MACROS __STDC_LIMIT_MACROS
    _WIN32_WINNT=0x0A00 WINVER=0x0A00 _FILE_OFFSET_BITS=64
    _POSIX_THREAD_SAFE_FUNCTIONS)
  add_compile_options(-mno-ms-bitfields -fno-exceptions
    $<$<COMPILE_LANGUAGE:CXX>:-fsized-deallocation>)
  add_link_options(-static)

  # This supervisor owns the fixture's real Windows process tree. It is
  # deliberately defined before the POSIX component adds its global link.
  add_executable(unix_rights_job_runner ../revocable-component/job_runner.cc)
  target_compile_options(unix_rights_job_runner PRIVATE -Wall -Wextra -Werror)
  target_link_options(unix_rights_job_runner PRIVATE -municode)
  # Characterize the real AF_UNIX provider without the compatibility layer.
  # This target must also precede the POSIX component's global link settings.
  add_executable(native_unix_abort_probe native_unix_abort_probe.cc)
  target_compile_options(native_unix_abort_probe PRIVATE -Wall -Wextra -Werror)
  target_link_libraries(native_unix_abort_probe PRIVATE ws2_32)

  include("${GESHER_ROOT}/compat/posix/posix.cmake")
  add_executable(binderd "${GESHER_ROOT}/compat/binder/binderd.cc"
    "${GESHER_ROOT}/compat/binder/brokered_network.cc"
    "${GESHER_ROOT}/compat/binder/loopback_relay.cc"
    "${GESHER_ROOT}/compat/posix/src/rooted_storage.cc"
    "${GESHER_ROOT}/compat/posix/src/internal.cc"
    "${GESHER_ROOT}/compat/posix/src/binder_endpoint.cc"
    "${GESHER_ROOT}/compat/binder/protected_bootstrap.cc"
    "${GESHER_ROOT}/compat/binder/protected_peers.cc"
    "${GESHER_ROOT}/compat/binder/protected_shared_memory.cc"
    "${GESHER_ROOT}/compat/binder/protected_file_transfer.cc"
    "${GESHER_ROOT}/compat/framework/app_container.cc"
    "${GESHER_ROOT}/compat/usb_storage/native_network_policy.cc")
  target_compile_options(binderd PRIVATE -Wall -Wextra -Werror
    "SHELL:-idirafter ${AOSP_DIR}/bionic/libc/kernel/uapi")
  # binderd is built exactly as cmake/aosp/servicemanager.cmake builds it.
  target_compile_definitions(binderd PRIVATE GESHER_PROTECTED_BINDER GESHER_RECORD_LOCK_BROKER=1)
  target_compile_options(binderd PRIVATE -fexceptions)
  target_link_libraries(binderd PRIVATE bcrypt advapi32 ole32 shell32 uuid kernel32 powrprof ws2_32 fwpuclnt iphlpapi mincore)
  add_executable(unix_rights_process_test "${GESHER_ROOT}/tests/native/unix_rights_process_test.cc")
  # Additional native POSIX execution of the exact guest fixture; the full
  # project CI separately runs it through bionic and the Android ELF loader.
  add_executable(unix_rights_guest_contract guest_main.c "${GESHER_ROOT}/tests/native/unix_rights_test.c")
  add_executable(unix_seqpacket_guest_contract guest_main.c "${GESHER_ROOT}/tests/native/unix_seqpacket_test.c")
  add_executable(binder_probe "${GESHER_ROOT}/probes/binder/binder_probe.cc")
  foreach(probe unix_rights_process_test unix_rights_guest_contract unix_seqpacket_guest_contract binder_probe)
    target_compile_options(${probe} PRIVATE -Wall -Wextra -Werror
      "SHELL:-idirafter ${AOSP_DIR}/bionic/libc/kernel/uapi")
  endforeach()
endif()

foreach(probe last_close transferred_close socket_identity linger_contract path_contract)
  add_executable(${probe} "${probe}.c")
  target_compile_options(${probe} PRIVATE -Wall -Wextra -Werror)
  if(WIN32)
    target_link_libraries(${probe} PRIVATE gesher_posix)
  endif()
endforeach()
