# Gesher (devices track, docs/devices.md): hardware-backed device APIs on
# Windows. The natives join libandroid_runtime's builtin library
# (android_runtime.cc calls register_gesher_devices after the device
# stand-ins, so the real tables replace them). Windows' APIs are reached at
# run time (combase's WinRT functions, Media Foundation), so dalvikvm starts
# on Windows editions without them.
target_sources(framework_runtime PRIVATE
  ${CMAKE_SOURCE_DIR}/compat/devices/bluetooth.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/bluetooth_jni.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/bluetooth_test.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/bluetooth_win.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/camera_frames.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/caption_jni.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/caption_win.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/brokered_camera.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/camera_metadata_jni.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/camera_ndk.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/camera_mf.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/devices_jni.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/hello_jni.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/hello_owner.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/hello_win.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/location_win.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/sensors.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/sensors_jni.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/sensors_ndk.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/webauthn_jni.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/webauthn_win.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/speech_jni.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/speech_win.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/speech_recognition_jni.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/speech_recognition_win.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/share_jni.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/share_win.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/winrt.cc
  # NFC reader mode (docs/decisions/0099-nfc-reader-mode-over-pcsc.md).
  ${CMAKE_SOURCE_DIR}/compat/devices/nfc/brokered_nfc.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/nfc/nfc_jni.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/nfc/nfc_reader.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/nfc/nfc_session.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/nfc/pcsc_win.cc)
target_include_directories(framework_runtime PRIVATE ${CMAKE_SOURCE_DIR}/compat/devices
  ${CMAKE_SOURCE_DIR}/compat/bionic/include  # gesher/rgba_buffers.h
  ${AOSP_DIR}/frameworks/native/include)  # android/sensor.h
target_link_libraries(framework_runtime PUBLIC ole32)
# Location: the GNSS receiver's device interface (CM_Get_Device_Interface_List).
target_link_libraries(framework_runtime PUBLIC cfgmgr32)
target_sources(binderd PRIVATE
  ${CMAKE_SOURCE_DIR}/compat/devices/brokered_camera.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/camera_mf.cc)
target_include_directories(binderd PRIVATE ${CMAKE_SOURCE_DIR}/compat/devices)
target_compile_definitions(binderd PRIVATE GESHER_CAMERA_BROKER_HOST=1)
target_link_libraries(binderd PRIVATE mfuuid)
# NFC reader mode (docs/decisions/0099-nfc-reader-mode-over-pcsc.md): binderd
# authenticates the guest and relays its session to the desktop media host. It
# links no Smart Card code: its imports are a fixed, reviewed set.
target_compile_definitions(binderd PRIVATE GESHER_NFC_BROKER_HOST=1)
# Bluetooth (docs/bluetooth.md): Winsock's AF_BTH sockets and WSASetService for
# RFCOMM; IID_IUnknown. BluetoothApis.dll and the WinRT classes are found at run time.
# Speech synthesis (docs/tts.md): IID_IStream; shcore.dll's
# CreateStreamOverRandomAccessStream is found at run time.
# Speech recognition (docs/speech-recognition.md): IID_IStream; SAPI's classes are
# created through COM (sapi.dll), so nothing more is linked.
target_link_libraries(framework_runtime PUBLIC ws2_32 uuid)
# NFC reader mode: the Smart Card service (winscard.dll), called by the desktop
# user's own processes only; an AppContainer app goes through binderd.
target_link_libraries(framework_runtime PUBLIC winscard)

# libcamera_metadata (system/media/camera/Android.bp): the metadata buffers
# behind CameraMetadataNative (camera_metadata_jni.cc).
set(_camera_metadata "${AOSP_DIR}/system/media/camera")
add_library(camera_metadata STATIC ${_camera_metadata}/src/camera_metadata.c
  ${CMAKE_SOURCE_DIR}/compat/devices/camera_metadata_compat.c)
target_include_directories(camera_metadata PUBLIC ${_camera_metadata}/include
  ${AOSP_DIR}/system/media/private/camera/include)
target_link_libraries(camera_metadata PUBLIC cutils log)
target_compile_definitions(camera_metadata PRIVATE LOG_NDEBUG=1)
# The Windows C runtime has no dprintf (camera_metadata_compat.h).
target_compile_options(camera_metadata PRIVATE
  -include ${CMAKE_SOURCE_DIR}/compat/devices/camera_metadata_compat.h)
target_link_libraries(framework_runtime PUBLIC camera_metadata)

# NFC reader mode over PC/SC (docs/decisions/0099-nfc-reader-mode-over-pcsc.md).
# framework_runtime (above) links the JNI, the sessions and the winscard backend;
# binderd and gesher-media-host serve brokered sessions.
# nfc_reader_test runs the logic over a backend defined in the test itself;
# nfc_reader_probe (manual) runs the production winscard backend on a real PC.
add_executable(nfc_reader_test ${CMAKE_SOURCE_DIR}/tests/native/nfc_reader_test.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/nfc/nfc_reader.cc)
target_include_directories(nfc_reader_test PRIVATE ${CMAKE_SOURCE_DIR}/compat/devices)
target_compile_options(nfc_reader_test PRIVATE -Wall -Wextra -Werror)
# nfc_broker_test: reader-mode sessions and the broker wire, the app side and
# ServeBrokeredNfc over a real Windows pipe, the host over the test's own backend.
add_executable(nfc_broker_test ${CMAKE_SOURCE_DIR}/tests/native/nfc_broker_test.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/nfc/brokered_nfc.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/nfc/nfc_session.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/nfc/nfc_reader.cc)
target_include_directories(nfc_broker_test PRIVATE ${CMAKE_SOURCE_DIR}/compat/devices)
target_compile_options(nfc_broker_test PRIVATE -Wall -Wextra -Werror)
add_executable(nfc_reader_probe EXCLUDE_FROM_ALL ${CMAKE_SOURCE_DIR}/tests/native/nfc_reader_probe.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/nfc/nfc_reader.cc
  ${CMAKE_SOURCE_DIR}/compat/devices/nfc/pcsc_win.cc)
target_include_directories(nfc_reader_probe PRIVATE ${CMAKE_SOURCE_DIR}/compat/devices)
target_compile_options(nfc_reader_probe PRIVATE -Wall -Wextra -Werror)
target_link_libraries(nfc_reader_probe PRIVATE winscard)
