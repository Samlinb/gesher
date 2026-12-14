add_executable(gesher-usb-authority
  usb_authority_service.cc
  protected_runtime.rc
  authority_launch.cc
  authority_peer.cc
  binder_authority_control.cc
  binder_listener_factory.cc
  protected_identity.cc
  protected_runtime_session.cc
  private_device_authority.cc
  private_device_diagnostics.cc
  private_device_client.cc
  desktop_resources.cc
  desktop_proxy.cc
  native_network_policy.cc
  compiler_worker.cc
  compiler_admission.cc
  private_data_migration.cc
  portable_data_cipher.cc
  private_system_view.cc
  ../framework/legacy_keystore_archive.cc
  protected_usb_observation.cc
  ${CMAKE_CURRENT_LIST_DIR}/../devsvc/usb_storage_observation.cc
  ${CMAKE_CURRENT_LIST_DIR}/../devsvc/usb_winusb.cc
  protected_signal.cc
  block_session.cc
  block_channel.cc
  block_broker_server.cc
  host_disk.cc
  ${CMAKE_CURRENT_LIST_DIR}/../framework/app_container.cc)
set_target_properties(gesher-usb-authority PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
target_include_directories(gesher-usb-authority PRIVATE ${CMAKE_CURRENT_LIST_DIR} ${CMAKE_CURRENT_LIST_DIR}/../posix/include)
target_compile_options(gesher-usb-authority PRIVATE -Wall -Wextra -Werror -fexceptions)
target_link_options(gesher-usb-authority PRIVATE -municode)
target_link_libraries(gesher-usb-authority PRIVATE advapi32 bcrypt crypt32 winhttp ole32 shell32 shlwapi xmllite uuid wtsapi32 fwpuclnt iphlpapi ws2_32
  userenv user32 comctl32 setupapi cfgmgr32 winusb)

# Actual native Win32 sockets under an actual AppContainer: run on elevated
# Windows CI. No mocked WFP engine or POSIX interposition is used.
add_executable(native_network_policy_test EXCLUDE_FROM_ALL
  ${CMAKE_CURRENT_LIST_DIR}/../../tests/native/native_network_policy_test.cc
  native_network_policy.cc ../framework/app_container.cc)
set_target_properties(native_network_policy_test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
target_compile_options(native_network_policy_test PRIVATE -Wall -Wextra -Werror -fexceptions)
target_link_options(native_network_policy_test PRIVATE -municode -static)
target_link_libraries(native_network_policy_test PRIVATE fwpuclnt iphlpapi ws2_32 advapi32 userenv bcrypt ole32 shell32 uuid netapi32)

# Full launch validation needs a disposable LocalSystem test host with an
# ordinary desktop user logged on. The default invocation tests refusal.
add_executable(usb_authority_launch_test EXCLUDE_FROM_ALL
  ${CMAKE_CURRENT_LIST_DIR}/../../tests/native/usb_authority_launch_test.cc
  ${CMAKE_CURRENT_LIST_DIR}/../framework/app_container.cc
  authority_launch.cc
  authority_peer.cc
  binder_listener_factory.cc
  binder_authority_control.cc)
target_compile_options(usb_authority_launch_test PRIVATE -Wall -Wextra -Werror -fexceptions)
target_link_options(usb_authority_launch_test PRIVATE -municode)
target_link_libraries(usb_authority_launch_test PRIVATE advapi32 bcrypt ole32 wtsapi32)

# Exercise the production compiler argument admission and Windows migration
# primitives without installing a service or opening ordinary application data.
add_executable(compiler_admission_test EXCLUDE_FROM_ALL
  ${CMAKE_CURRENT_LIST_DIR}/../../tests/native/compiler_admission_test.cc
  compiler_admission.cc)
set_target_properties(compiler_admission_test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
target_compile_options(compiler_admission_test PRIVATE -Wall -Wextra -Werror -fexceptions)

add_executable(private_data_migration_test EXCLUDE_FROM_ALL
  ${CMAKE_CURRENT_LIST_DIR}/../../tests/native/private_data_migration_test.cc
  portable_data_cipher.cc)
set_target_properties(private_data_migration_test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
target_compile_options(private_data_migration_test PRIVATE -Wall -Wextra -Werror -fexceptions)
target_link_options(private_data_migration_test PRIVATE -municode)
target_link_libraries(private_data_migration_test PRIVATE advapi32 bcrypt crypt32)

add_executable(protected_owner_revocation_test EXCLUDE_FROM_ALL
  ${CMAKE_CURRENT_LIST_DIR}/../../tests/native/protected_owner_revocation_test.cc
  ../framework/app_container.cc)
set_target_properties(protected_owner_revocation_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
target_compile_options(protected_owner_revocation_test PRIVATE -Wall -Wextra -Werror -fexceptions)
target_link_options(protected_owner_revocation_test PRIVATE -municode)
target_link_libraries(protected_owner_revocation_test PRIVATE advapi32 ole32)

# Actual NTFS DACLs and the production immutable-source verifier. No service
# installation or token-privilege changes are part of this isolated fixture.
add_executable(private_system_view_acl_test EXCLUDE_FROM_ALL
  ${CMAKE_CURRENT_LIST_DIR}/../../tests/native/private_system_view_acl_test.cc
  private_data_migration.cc portable_data_cipher.cc ../framework/app_container.cc)
set_target_properties(private_system_view_acl_test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
target_compile_options(private_system_view_acl_test PRIVATE -Wall -Wextra -Werror -fexceptions)
target_link_options(private_system_view_acl_test PRIVATE -municode)
target_link_libraries(private_system_view_acl_test PRIVATE advapi32 bcrypt crypt32 ole32 shell32 psapi)

add_executable(portable_data_cipher_test EXCLUDE_FROM_ALL
  ${CMAKE_CURRENT_LIST_DIR}/../../tests/native/portable_data_cipher_test.cc portable_data_cipher.cc)
set_target_properties(portable_data_cipher_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
target_compile_options(portable_data_cipher_test PRIVATE -Wall -Wextra -Werror -fexceptions)
target_link_options(portable_data_cipher_test PRIVATE -municode)
target_link_libraries(portable_data_cipher_test PRIVATE bcrypt)

add_executable(portable_data_archive_test EXCLUDE_FROM_ALL
  ${CMAKE_CURRENT_LIST_DIR}/../../tests/native/portable_data_archive_test.cc portable_data_cipher.cc)
set_target_properties(portable_data_archive_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
target_compile_options(portable_data_archive_test PRIVATE -Wall -Wextra -Werror -fexceptions)
target_link_options(portable_data_archive_test PRIVATE -municode)
target_link_libraries(portable_data_archive_test PRIVATE advapi32 bcrypt crypt32)

# Original desktop files and user selection stay under the WTS identity. The
# service redeems only disk handles; this helper has no private process access.
add_executable(gesher-filesystem-host
  ../binder/filesystem_desktop_host.cc
  ../devsvc/document_picker.cc
  ../devsvc/url_handlers_win.cc
  ../devsvc/camera_image_framing_win.cc
  ../posix/src/rooted_storage.cc
  ../posix/src/internal.cc)
set_target_properties(gesher-filesystem-host PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
target_compile_options(gesher-filesystem-host PRIVATE -Wall -Wextra -Werror -fexceptions -municode)
target_link_options(gesher-filesystem-host PRIVATE -municode)
target_include_directories(gesher-filesystem-host PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../posix/include)
target_link_libraries(gesher-filesystem-host PRIVATE ole32 uuid shell32 user32 gdi32 comctl32 windowscodecs shlwapi mincore)

add_executable(private_device_diagnostics_test EXCLUDE_FROM_ALL
  ${CMAKE_CURRENT_LIST_DIR}/../../tests/native/private_device_diagnostics_test.cc)
set_target_properties(private_device_diagnostics_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
target_compile_options(private_device_diagnostics_test PRIVATE -Wall -Wextra -Werror -fexceptions)
target_link_options(private_device_diagnostics_test PRIVATE -municode)
target_link_libraries(private_device_diagnostics_test PRIVATE advapi32 bcrypt ole32 shell32 uuid)
