# Binder across processes on Windows (docs/decisions/0015-services-binder-ipc.md,
# docs/services.md): binderd, the broker that plays the binder driver for
# gesher-base's /dev/binder (compat/posix/src/binder.cc); frameworks/native's
# servicemanager; and their probes, run in CI on Windows.

set(_uapi "${AOSP_DIR}/bionic/libc/kernel/uapi")

# binderd: Win32 only, with the driver's ABI from bionic's uapi header,
# searched after gesher-base's <linux/*.h>.
add_executable(binderd ${CMAKE_SOURCE_DIR}/compat/binder/binderd.cc
  ${CMAKE_SOURCE_DIR}/compat/binder/brokered_network.cc
  ${CMAKE_SOURCE_DIR}/compat/binder/loopback_relay.cc
  ${CMAKE_SOURCE_DIR}/compat/posix/src/rooted_storage.cc
  ${CMAKE_SOURCE_DIR}/compat/posix/src/internal.cc
  ${CMAKE_SOURCE_DIR}/compat/posix/src/binder_endpoint.cc
  ${CMAKE_SOURCE_DIR}/compat/binder/protected_bootstrap.cc
  ${CMAKE_SOURCE_DIR}/compat/binder/protected_peers.cc
  ${CMAKE_SOURCE_DIR}/compat/binder/protected_shared_memory.cc
  ${CMAKE_SOURCE_DIR}/compat/binder/protected_file_transfer.cc
  ${CMAKE_SOURCE_DIR}/compat/framework/app_container.cc
  ${CMAKE_SOURCE_DIR}/compat/usb_storage/native_network_policy.cc)
target_compile_definitions(binderd PRIVATE GESHER_PROTECTED_BINDER)
set_source_files_properties(
  ${CMAKE_SOURCE_DIR}/compat/binder/protected_bootstrap.cc
  ${CMAKE_SOURCE_DIR}/compat/binder/protected_peers.cc
  ${CMAKE_SOURCE_DIR}/compat/binder/protected_shared_memory.cc
  ${CMAKE_SOURCE_DIR}/compat/binder/protected_file_transfer.cc
  PROPERTIES COMPILE_OPTIONS "-fexceptions")
target_compile_definitions(binderd PRIVATE GESHER_RECORD_LOCK_BROKER=1)
target_compile_options(binderd PRIVATE -Wall -Wextra -Werror -fexceptions "SHELL:-idirafter ${_uapi}")
# The descriptor broker's tokens (ADR 0088) come from BCryptGenRandom; the
# sandboxed pipe's security descriptor (ADR 0090) from app_container.cc.
# Resolve ordinary imports before mincore's umbrella API-set library. Only
# precise interrupt-time APIs require mincore; keep the broker's explicit
# system-DLL contract identical to the rest of gesher_posix.
target_link_libraries(binderd PRIVATE bcrypt advapi32 ole32 shell32 uuid kernel32 powrprof ws2_32 fwpuclnt iphlpapi mincore)

add_executable(binder_protected_admission_test EXCLUDE_FROM_ALL
  ${CMAKE_SOURCE_DIR}/tests/native/binder_protected_admission_test.cc
  ${CMAKE_SOURCE_DIR}/compat/posix/src/socket_shared.cc
  ${CMAKE_SOURCE_DIR}/compat/binder/brokered_network.cc
  ${CMAKE_SOURCE_DIR}/compat/binder/loopback_relay.cc
  ${CMAKE_SOURCE_DIR}/compat/binder/protected_bootstrap.cc
  ${CMAKE_SOURCE_DIR}/compat/binder/protected_peers.cc
  ${CMAKE_SOURCE_DIR}/compat/binder/protected_shared_memory.cc
  ${CMAKE_SOURCE_DIR}/compat/binder/protected_file_transfer.cc
  ${CMAKE_SOURCE_DIR}/compat/framework/app_container.cc
  ${CMAKE_SOURCE_DIR}/compat/usb_storage/native_network_policy.cc)
target_compile_definitions(binder_protected_admission_test PRIVATE
  GESHER_PROTECTED_BINDER GESHER_BINDER_PEER_FIXTURE)
target_compile_options(binder_protected_admission_test PRIVATE -Wall -Wextra -Werror -fexceptions
  "SHELL:-idirafter ${_uapi}")
# This Win32-only fixture must not inherit the directory-wide gesher_posix link,
# whose replacement symbols reject its real Winsock controls.
set_target_properties(binder_protected_admission_test PROPERTIES LINK_LIBRARIES "bcrypt;advapi32;ole32;shell32;uuid;ws2_32;fwpuclnt;iphlpapi")
add_dependencies(binder_protected_admission_test native_network_policy_test)

add_executable(raw_dns_probe EXCLUDE_FROM_ALL ${CMAKE_SOURCE_DIR}/tests/native/raw_dns_probe.cc)
target_compile_options(raw_dns_probe PRIVATE -Wall -Wextra -Werror)
set_target_properties(raw_dns_probe PROPERTIES LINK_LIBRARIES "kernel32")
add_dependencies(binder_protected_admission_test raw_dns_probe)

add_executable(raw_dns_transport_test EXCLUDE_FROM_ALL
  ${CMAKE_SOURCE_DIR}/tests/native/raw_dns_transport_test.cc)
target_compile_options(raw_dns_transport_test PRIVATE -Wall -Wextra -Werror)
set_target_properties(raw_dns_transport_test PROPERTIES LINK_LIBRARIES "ws2_32;iphlpapi")

add_executable(binder_legacy_name_resolution_test EXCLUDE_FROM_ALL
  ${CMAKE_SOURCE_DIR}/tests/native/binder_legacy_name_resolution_test.cc
  ${CMAKE_SOURCE_DIR}/compat/binder/brokered_network.cc
  ${CMAKE_SOURCE_DIR}/compat/binder/loopback_relay.cc
  ${CMAKE_SOURCE_DIR}/compat/framework/app_container.cc)
target_compile_options(binder_legacy_name_resolution_test PRIVATE -Wall -Wextra -Werror -fexceptions
  "SHELL:-idirafter ${_uapi}")
target_link_options(binder_legacy_name_resolution_test PRIVATE -municode)
target_link_libraries(binder_legacy_name_resolution_test PRIVATE bcrypt advapi32 ole32 shell32 uuid ws2_32 iphlpapi)

# Read-only cross-package APK resources use the production broker/rooted APIs.
# This host fixture has no ART dependency; actual widget inflation remains an ART gate.
add_executable(package_resources_broker_test EXCLUDE_FROM_ALL
  ${CMAKE_SOURCE_DIR}/tests/native/package_resources_broker_test.cc
  ${CMAKE_SOURCE_DIR}/compat/posix/src/rooted_storage.cc
  ${CMAKE_SOURCE_DIR}/compat/posix/src/internal.cc)
target_include_directories(package_resources_broker_test PRIVATE ${CMAKE_SOURCE_DIR}/compat/posix/include)
target_compile_options(package_resources_broker_test PRIVATE -Wall -Wextra -Werror -fexceptions
  -ffunction-sections -fdata-sections)
target_link_options(package_resources_broker_test PRIVATE -Wl,--gc-sections)
set_target_properties(package_resources_broker_test PROPERTIES LINK_LIBRARIES "bcrypt;advapi32;kernel32;mincore")

# The production relay retains its TCP endpoint and exchanges data over a real
# named pipe. This transport fixture is separate from actual ART integration.
add_executable(loopback_relay_test EXCLUDE_FROM_ALL
  ${CMAKE_SOURCE_DIR}/tests/native/loopback_relay_test.cc
  ${CMAKE_SOURCE_DIR}/compat/binder/loopback_relay.cc)
set_target_properties(loopback_relay_test PROPERTIES LINK_LIBRARIES "ws2_32")
target_compile_options(loopback_relay_test PRIVATE -Wall -Wextra -Werror)

# UDP uses the production message lane, retaining one actual host socket and
# packet boundaries, empty packets, source metadata and bounded packet credits.
add_executable(loopback_datagram_test EXCLUDE_FROM_ALL
  ${CMAKE_SOURCE_DIR}/tests/native/loopback_datagram_test.cc
  ${CMAKE_SOURCE_DIR}/compat/binder/loopback_relay.cc)
set_target_properties(loopback_datagram_test PROPERTIES LINK_LIBRARIES "ws2_32")
target_compile_options(loopback_datagram_test PRIVATE -Wall -Wextra -Werror)

add_executable(retained_socket_fork_test EXCLUDE_FROM_ALL
  ${CMAKE_SOURCE_DIR}/tests/native/retained_socket_fork_test.cc)
target_compile_options(retained_socket_fork_test PRIVATE -Wall -Wextra -Werror)
target_link_libraries(retained_socket_fork_test PRIVATE gesher_posix ws2_32)

add_executable(relay_epoll_edges_test EXCLUDE_FROM_ALL
  ${CMAKE_SOURCE_DIR}/tests/native/relay_epoll_edges_test.cc)
target_compile_options(relay_epoll_edges_test PRIVATE -Wall -Wextra -Werror)
target_link_options(relay_epoll_edges_test PRIVATE -municode)
target_link_libraries(relay_epoll_edges_test PRIVATE gesher_posix ws2_32)

add_executable(loopback_relay_frames_test EXCLUDE_FROM_ALL
  ${CMAKE_SOURCE_DIR}/tests/native/loopback_relay_frames_test.cc)
set_target_properties(loopback_relay_frames_test PROPERTIES LINK_LIBRARIES "ws2_32")
target_compile_options(loopback_relay_frames_test PRIVATE -Wall -Wextra -Werror)

# Real Windows TLS/FLS exit and the actual native fork exit gate. The fixture
# declares only unused logging/cloned-child boundaries; it never clones ART.
add_executable(relay_worker_exit_test EXCLUDE_FROM_ALL
  ${CMAKE_SOURCE_DIR}/tests/native/relay_worker_exit_test.cc
  ${CMAKE_SOURCE_DIR}/compat/binder/loopback_relay.cc
  ${CMAKE_SOURCE_DIR}/compat/posix/src/fork_locks.cc)
target_include_directories(relay_worker_exit_test PRIVATE ${CMAKE_SOURCE_DIR}/compat/posix/include)
target_compile_definitions(relay_worker_exit_test PRIVATE GESHER_RELAY_EXIT_TEST_BOUNDARIES)
target_compile_options(relay_worker_exit_test PRIVATE -Wall -Wextra -Werror)
set_target_properties(relay_worker_exit_test PROPERTIES LINK_LIBRARIES "ws2_32")

add_executable(canonical_file_name_test EXCLUDE_FROM_ALL
  ${CMAKE_SOURCE_DIR}/tests/native/canonical_file_name_test.cc)
target_include_directories(canonical_file_name_test PRIVATE ${CMAKE_SOURCE_DIR}/compat/posix/include)
target_compile_options(canonical_file_name_test PRIVATE -Wall -Wextra -Werror)
target_link_options(canonical_file_name_test PRIVATE -municode)

# servicemanager, as vndservicemanager is built (no VINTF, no perfetto), with
# libcutils' multiuser.cpp (not in libcutils' Windows set) and a main of its
# own (compat/binder/servicemanager_main.cc).
set(_sm "${AOSP_DIR}/frameworks/native/cmds/servicemanager")
add_executable(servicemanager
  ${_sm}/Access.cpp ${_sm}/ServiceManager.cpp
  ${AOSP_DIR}/system/core/libcutils/multiuser.cpp
  ${CMAKE_SOURCE_DIR}/compat/binder/servicemanager_main.cc)
target_include_directories(servicemanager PRIVATE ${_sm} ${CMAKE_SOURCE_DIR}/compat/binder/include)
target_compile_definitions(servicemanager PRIVATE VENDORSERVICEMANAGER
  ANDROID_UTILS_REF_BASE_DISABLE_IMPLICIT_CONSTRUCTION)
target_link_libraries(servicemanager PRIVATE binder)
# libbinder's headers reach cutils/trace.h's <stdatomic.h> (C++23, as libbinder).
set_target_properties(servicemanager PROPERTIES CXX_STANDARD 23)
target_compile_options(servicemanager PRIVATE -Wall -Wextra -Werror -Wno-unused-parameter)

# The driver's ABI across processes (raw ioctls), and libbinder with
# servicemanager across processes.
add_executable(binder_probe ${CMAKE_SOURCE_DIR}/probes/binder/binder_probe.cc)
target_compile_options(binder_probe PRIVATE -Wall -Wextra -Werror "SHELL:-idirafter ${_uapi}")

# ADR0068/test88: independent real driver actors, also compiled for Android.
add_executable(binder_sg_actor EXCLUDE_FROM_ALL ${CMAKE_SOURCE_DIR}/tests/binder/sg-actor.cc)
target_compile_options(binder_sg_actor PRIVATE -Wall -Wextra -Werror "SHELL:-idirafter ${_uapi}")
add_executable(binder_sg_wire_peer EXCLUDE_FROM_ALL ${CMAKE_SOURCE_DIR}/tests/binder/sg-wire-peer.cc)
target_compile_options(binder_sg_wire_peer PRIVATE -Wall -Wextra -Werror "SHELL:-idirafter ${_uapi}")

add_executable(libbinder_probe ${CMAKE_SOURCE_DIR}/probes/binder/libbinder_probe.cc)
target_link_libraries(libbinder_probe PRIVATE binder)
set_target_properties(libbinder_probe PROPERTIES CXX_STANDARD 23)
target_compile_options(libbinder_probe PRIVATE -Wall -Wextra -Werror -Wno-unused-parameter)
