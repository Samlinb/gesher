// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// Camera frame rates through the protected camera broker (gesher-runtime/gesher#785).
//
// The production guest half of compat/devices/brokered_camera.cc (guest_side.cc) talks to
// its production host half (host_side.cc) over a real pipe: a named pipe on Windows, a
// socketpair behind posix_win32/windows.h on Linux. Only Media Foundation is replaced, by
// devices and captures whose rates the test sets. Scripted peers write the wire by hand to
// check that the guest refuses malformed rate lists and that both halves refuse a peer of
// another protocol version.
//
// Wire format (version 2), little-endian, as both halves send it:
//   list, host to guest: u32 version, u32 status length + bytes, u32 devices; per device
//     u32 id length + bytes, u32 name length + bytes, u8 autofocus, u32 sizes; per size
//     i32 width, i32 height, i64 minimum frame duration (ns), u32 rates, i64 duration each
//   open, guest to host: u32 version, i32 width, i32 height, u32 id length + bytes,
//     102-byte attribution; host to guest: u32 version, HRESULT, i32 width, i32 height,
//     i64 configured frame duration (ns); guest to host: u8 ACK (2)
//   rate, guest to host: u8 command (5), i32 max fps; host to guest: HRESULT,
//     u8 reachable, i64 frame duration (ns)
#include "fixture.h"

#include "../../../compat/devices/brokered_camera.h"

#include <atomic>
#include <chrono>
#include <cwchar>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace {

namespace camera = gesher::devices::camera;
using camera::Capture;
using camera::Device;

constexpr uint32_t kProtocolVersion = 0x47430002;
constexpr uint32_t kMaxRatesPerSize = 64;
constexpr int64_t k30Fps = 33333334;
constexpr int64_t k15Fps = 66666667;
constexpr int64_t k5Fps = 200000000;
constexpr HRESULT kMfInvalidRequest = static_cast<HRESULT>(0xC00D36B2u);  // MF_E_INVALIDREQUEST

int failures = 0;

void Expect(bool condition, const char* name, const std::string& detail = {}) {
  if (condition) {
    std::printf("PASS  %s\n", name);
  } else {
    ++failures;
    std::printf("FAIL  %s%s%s\n", name, detail.empty() ? "" : ": ", detail.c_str());
  }
  std::fflush(stdout);
}

std::string Hex(HRESULT value) {
  char text[16];
  std::snprintf(text, sizeof(text), "0x%08X", static_cast<unsigned>(value));
  return text;
}

// --- Pipes -----------------------------------------------------------------------------

struct PipePair {
  HANDLE host = INVALID_HANDLE_VALUE;
  HANDLE guest = INVALID_HANDLE_VALUE;
};

#ifdef _WIN32
PipePair CreatePipePair() {
  static std::atomic<int> serial{0};
  wchar_t name[96];
  swprintf(name, 96, L"\\\\.\\pipe\\gesher-camera-broker-test-%lu-%d", GetCurrentProcessId(),
           serial.fetch_add(1));
  PipePair pair;
  pair.host = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX,
                               PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 65536, 65536,
                               0, nullptr);
  pair.guest = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0,
                           nullptr);
  if (pair.host != INVALID_HANDLE_VALUE && !ConnectNamedPipe(pair.host, nullptr) &&
      GetLastError() != ERROR_PIPE_CONNECTED) {
    std::abort();
  }
  return pair;
}
#else
PipePair CreatePipePair() {
  int fds[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) std::abort();
  return {posix_win32::FromDescriptor(fds[0]), posix_win32::FromDescriptor(fds[1])};
}
#endif

// The guest end as binder_endpoint::OpenCamera gives it: byte mode, nonblocking.
HANDLE AsGuestEnd(HANDLE pipe) {
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (!SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr)) std::abort();
  return pipe;
}

// A scripted peer's blocking reads and writes.
bool WriteAll(HANDLE pipe, const void* data, size_t size) {
  auto* bytes = static_cast<const uint8_t*>(data);
  while (size) {
    DWORD moved = 0;
    if (!WriteFile(pipe, bytes, static_cast<DWORD>(size), &moved, nullptr)) return false;
    bytes += moved;
    size -= moved;
  }
  return true;
}

bool ReadAll(HANDLE pipe, void* data, size_t size) {
  auto* bytes = static_cast<uint8_t*>(data);
  while (size) {
    DWORD moved = 0;
    if (!ReadFile(pipe, bytes, static_cast<DWORD>(size), &moved, nullptr) || moved == 0) {
      return false;
    }
    bytes += moved;
    size -= moved;
  }
  return true;
}

// Reads until the other side closes its end; true when it did.
bool AwaitPeerClose(HANDLE pipe) {
  uint8_t byte = 0;
  while (ReadAll(pipe, &byte, 1)) {
  }
  return true;
}

// The bytes a scripted peer sends.
class Wire {
 public:
  template <typename T>
  Wire& Put(T value) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
    bytes_.insert(bytes_.end(), bytes, bytes + sizeof(T));
    return *this;
  }
  Wire& Text(const std::string& text) {
    Put(static_cast<uint32_t>(text.size()));
    bytes_.insert(bytes_.end(), text.begin(), text.end());
    return *this;
  }
  bool SendTo(HANDLE pipe) const { return WriteAll(pipe, bytes_.data(), bytes_.size()); }

 private:
  std::vector<uint8_t> bytes_;
};

// --- The host's devices and captures (Media Foundation's place) --------------------------

Device WebcamWithRates() {
  Device device;
  device.id = "\\\\?\\usb#vid_test&pid_0001#webcam";
  device.name = "Test webcam";
  device.autofocus = true;
  device.sizes = {{640, 480}, {320, 240}, {160, 120}};
  device.min_frame_durations_ns = {k30Fps, k30Fps, 0};
  device.frame_durations_ns = {{k30Fps, k15Fps, k5Fps}, {k30Fps}, {}};
  return device;
}

// A capture whose rate selection the test scripts. Reads and rate changes must never
// overlap: the in-process camera takes jni_read_mutex for both.
class ScriptedCapture final : public Capture {
 public:
  struct Script {
    HRESULT rate_result = S_OK;
    bool reachable = true;
    int64_t duration_after = 0;
  };

  ScriptedCapture(int w, int h, int64_t configured_duration) {
    width = w;
    height = h;
    frame_duration_ns = configured_duration;
    backend = camera::CaptureBackend::kMfDevice;
  }

  HRESULT Read(uint8_t* nv12) override {
    Enter();
    std::memset(nv12, 0x5A, static_cast<size_t>(width) * height * 3 / 2);
    reads.fetch_add(1);
    Leave();
    return S_OK;
  }

  HRESULT SetRate(int max_fps, bool* reachable) override {
    Enter();
    requested_fps.store(max_fps);
    rate_calls.fetch_add(1);
    const Script now = script();
    *reachable = now.reachable;
    if (SUCCEEDED(now.rate_result)) frame_duration_ns = now.duration_after;
    // Something that happens while the device changes its rate (a grant revoked).
    if (during_rate) during_rate();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    Leave();
    return now.rate_result;
  }

  static Script& script() {
    static Script value;
    return value;
  }
  static inline std::function<void()> during_rate;
  static inline std::atomic<int> requested_fps{0};
  static inline std::atomic<int> rate_calls{0};
  static inline std::atomic<int> reads{0};
  static inline std::atomic<bool> overlapped{false};

 private:
  void Enter() {
    if (busy_.exchange(true)) overlapped.store(true);
  }
  void Leave() { busy_.store(false); }
  std::atomic<bool> busy_{false};
};

std::atomic<int> host_opens{0};

void UseScriptedHost(int64_t configured_duration) {
  camera_broker_test::host_devices = {WebcamWithRates()};
  ScriptedCapture::script() = {};
  ScriptedCapture::during_rate = nullptr;
  ScriptedCapture::requested_fps = 0;
  ScriptedCapture::rate_calls = 0;
  ScriptedCapture::reads = 0;
  ScriptedCapture::overlapped = false;
  host_opens = 0;
  camera_broker_test::open_host_capture = [configured_duration](const std::string&, int width,
                                                                int height, HRESULT* hr) {
    host_opens.fetch_add(1);
    *hr = S_OK;
    return std::make_unique<ScriptedCapture>(width, height, configured_duration);
  };
}

// --- Serving the guest ---------------------------------------------------------------------

std::atomic<bool> host_authorized{true};

// Each OpenCamera call gets a pipe served by the production host half on its own thread.
class ProductionHost {
 public:
  ProductionHost() {
    camera_broker_test::connect_guest = [this](bool info_only) {
      PipePair pair = CreatePipePair();
      threads_.emplace_back([host = pair.host, info_only] {
        camera::ServeBrokeredCamera(
            host, info_only, [] { return true; },
            [](const gesher::capture_policy::Attribution&) { return true; },
            [] { return host_authorized.load(); }, [] { return true; }, true);
        CloseHandle(host);
      });
      return AsGuestEnd(pair.guest);
    };
  }
  ~ProductionHost() {
    for (auto& thread : threads_) thread.join();
    camera_broker_test::connect_guest = nullptr;
  }

 private:
  std::vector<std::thread> threads_;
};

// Each OpenCamera call gets a pipe whose other end `peer` scripts.
class ScriptedHost {
 public:
  explicit ScriptedHost(std::function<void(HANDLE)> peer) {
    camera_broker_test::connect_guest = [this, peer](bool) {
      PipePair pair = CreatePipePair();
      threads_.emplace_back([host = pair.host, peer] {
        peer(host);
        CloseHandle(host);
      });
      return AsGuestEnd(pair.guest);
    };
  }
  ~ScriptedHost() {
    for (auto& thread : threads_) thread.join();
    camera_broker_test::connect_guest = nullptr;
  }

 private:
  std::vector<std::thread> threads_;
};

std::unique_ptr<Capture> OpenThroughBroker(const std::string& id, HRESULT* hr) {
  gesher::capture_policy::Attribution attribution;
  return camera::OpenBrokered(id, 640, 480, attribution, hr);
}

// --- Cases -----------------------------------------------------------------------------

void ListCarriesRates() {
  UseScriptedHost(k30Fps);
  std::string status;
  std::vector<Device> devices;
  {
    ProductionHost host;
    devices = camera_broker_test::ReadBrokeredList(&status);
  }
  const Device expected = WebcamWithRates();
  const bool one = devices.size() == 1;
  Expect(one && devices[0].sizes == expected.sizes && devices[0].autofocus,
         "list: the guest receives the host's device, sizes and autofocus");
  Expect(one && devices[0].min_frame_durations_ns == expected.min_frame_durations_ns,
         "list: each size's minimum frame duration crosses the broker (0 stays unknown)");
  Expect(one && devices[0].frame_durations_ns == expected.frame_durations_ns,
         "list: each size's frame durations cross the broker, fastest first");
}

void ListKeepsRatesWithTheirSizes() {
  UseScriptedHost(k30Fps);
  Device device = WebcamWithRates();
  // An odd width cannot be NV12: the host leaves the size out, and its rates with it.
  device.sizes.insert(device.sizes.begin(), {641, 480});
  device.min_frame_durations_ns.insert(device.min_frame_durations_ns.begin(), 16666667);
  device.frame_durations_ns.insert(device.frame_durations_ns.begin(), {16666667});
  // More rates than the wire carries for one size: the fastest ones are kept.
  device.frame_durations_ns[2].clear();
  for (uint32_t i = 0; i < kMaxRatesPerSize + 3; ++i) {
    device.frame_durations_ns[2].push_back(k30Fps + i);
  }
  camera_broker_test::host_devices = {device};
  std::vector<Device> devices;
  {
    ProductionHost host;
    std::string status;
    devices = camera_broker_test::ReadBrokeredList(&status);
  }
  const bool one = devices.size() == 1 && devices[0].sizes.size() == 3 &&
                   devices[0].frame_durations_ns.size() == 3;
  Expect(one && devices[0].sizes[0] == std::pair{640, 480} &&
             devices[0].frame_durations_ns[0] == std::vector<int64_t>{k30Fps, k15Fps, k5Fps},
         "list: a size the host leaves out takes its rates with it");
  Expect(one && devices[0].frame_durations_ns[1].size() == kMaxRatesPerSize &&
             devices[0].frame_durations_ns[1].front() == k30Fps,
         "list: a size's rates are bounded, fastest kept");
}

// A scripted host sending one device whose single 640x480 size has `min` and `rates`.
std::vector<Device> ListFromScriptedHost(int64_t min, const std::vector<int64_t>& rates,
                                         uint32_t declared_rates, std::string* status) {
  ScriptedHost host([&](HANDLE pipe) {
    Wire wire;
    wire.Put(kProtocolVersion).Text("scripted").Put(uint32_t{1});
    wire.Text("scripted-camera").Text("Scripted").Put(uint8_t{0}).Put(uint32_t{1});
    wire.Put(int32_t{640}).Put(int32_t{480}).Put(min).Put(declared_rates);
    for (int64_t rate : rates) wire.Put(rate);
    if (wire.SendTo(pipe)) AwaitPeerClose(pipe);
  });
  return camera_broker_test::ReadBrokeredList(status);
}

void GuestValidatesRates() {
  std::string status;
  auto accepted = ListFromScriptedHost(k30Fps, {k30Fps, k15Fps}, 2, &status);
  Expect(accepted.size() == 1 &&
             accepted[0].frame_durations_ns == std::vector<std::vector<int64_t>>{{k30Fps, k15Fps}},
         "guest validation: a well-formed rate list is accepted (control)");

  struct Malformed {
    const char* name;
    int64_t min;
    std::vector<int64_t> rates;
    uint32_t declared;
  };
  const Malformed cases[] = {
      {"guest validation: a zero frame duration is refused", 0, {0}, 1},
      {"guest validation: a negative frame duration is refused", -k30Fps, {-k30Fps}, 1},
      {"guest validation: rates not fastest first are refused", k15Fps, {k15Fps, k30Fps}, 2},
      {"guest validation: a repeated rate is refused", k30Fps, {k30Fps, k30Fps}, 2},
      {"guest validation: a minimum other than the fastest rate is refused", k15Fps,
       {k30Fps, k15Fps}, 2},
      {"guest validation: a minimum without rates is refused", k30Fps, {}, 0},
      {"guest validation: rates without a minimum are refused", 0, {k30Fps}, 1},
      {"guest validation: a negative unknown minimum is refused", -1, {}, 0},
      {"guest validation: more rates than one size may carry are refused", k30Fps, {k30Fps},
       kMaxRatesPerSize + 1},
  };
  for (const Malformed& malformed : cases) {
    status.clear();
    auto devices = ListFromScriptedHost(malformed.min, malformed.rates, malformed.declared, &status);
    Expect(devices.empty() && status != "scripted", malformed.name,
           std::to_string(devices.size()) + " devices, status \"" + status + "\"");
  }
}

void GuestRefusesVersionOneList() {
  // A version-1 host starts with its status text.
  ScriptedHost host([](HANDLE pipe) {
    Wire wire;
    wire.Text("old host").Put(uint32_t{1}).Text("old-camera").Text("Old").Put(uint8_t{0});
    wire.Put(uint32_t{1}).Put(int32_t{640}).Put(int32_t{480});
    if (wire.SendTo(pipe)) AwaitPeerClose(pipe);
  });
  std::string status;
  auto devices = camera_broker_test::ReadBrokeredList(&status);
  Expect(devices.empty() && status != "old host",
         "version: the guest refuses a version-1 host's device list",
         std::to_string(devices.size()) + " devices, status \"" + status + "\"");
}

void OpenReportsConfiguredRate() {
  UseScriptedHost(k30Fps);
  HRESULT hr = E_FAIL;
  std::unique_ptr<Capture> capture;
  {
    ProductionHost host;
    capture = OpenThroughBroker(WebcamWithRates().id, &hr);
    Expect(capture && hr == S_OK && capture->frame_duration_ns == k30Fps,
           "open: the configured frame duration crosses the broker",
           Hex(hr) + ", frame duration " +
               std::to_string(capture ? capture->frame_duration_ns : -1));
    capture.reset();
  }
  UseScriptedHost(0);
  {
    ProductionHost host;
    capture = OpenThroughBroker(WebcamWithRates().id, &hr);
    Expect(capture && capture->frame_duration_ns == 0,
           "open: a rate Windows does not state stays unknown (0)");
    capture.reset();
  }
}

void SetRateReachesHostCapture() {
  UseScriptedHost(k30Fps);
  ProductionHost host;
  HRESULT hr = E_FAIL;
  auto capture = OpenThroughBroker(WebcamWithRates().id, &hr);
  if (!capture) {
    Expect(false, "rate: open through the broker", Hex(hr));
    return;
  }
  std::vector<uint8_t> frame(640 * 480 * 3 / 2);

  ScriptedCapture::script() = {S_OK, true, k15Fps};
  bool reachable = false;
  hr = capture->SetRate(15, &reachable);
  Expect(hr == S_OK && reachable && ScriptedCapture::requested_fps == 15 &&
             capture->frame_duration_ns == k15Fps,
         "rate: SetRate(15) reaches the host capture and returns its new frame duration",
         Hex(hr) + ", host saw " + std::to_string(ScriptedCapture::requested_fps.load()) +
             " fps, duration " + std::to_string(capture->frame_duration_ns));
  Expect(capture->Read(frame.data()) == S_OK && frame[0] == 0x5A,
         "rate: frames keep coming after a rate change");

  ScriptedCapture::script() = {S_OK, false, k5Fps};
  hr = capture->SetRate(1, &reachable);
  Expect(hr == S_OK && !reachable && capture->frame_duration_ns == k5Fps,
         "rate: an unreachable target reports reachable false and the slowest rate");

  ScriptedCapture::script() = {kMfInvalidRequest, true, k30Fps};
  const int64_t before = capture->frame_duration_ns;
  hr = capture->SetRate(30, &reachable);
  Expect(hr == kMfInvalidRequest && capture->frame_duration_ns == before,
         "rate: a failed SetRate returns the host's HRESULT and keeps the rate it had",
         Hex(hr) + ", duration " + std::to_string(capture->frame_duration_ns));
  Expect(capture->Read(frame.data()) == S_OK, "rate: the capture still reads after a failure");
  capture.reset();
}

void SetRateIsSerializedWithReads() {
  UseScriptedHost(k30Fps);
  ProductionHost host;
  HRESULT hr = E_FAIL;
  auto capture = OpenThroughBroker(WebcamWithRates().id, &hr);
  if (!capture) {
    Expect(false, "rate: open for concurrent reads", Hex(hr));
    return;
  }
  ScriptedCapture::script() = {S_OK, true, k15Fps};
  std::atomic<bool> read_failed{false};
  std::thread reader([&] {
    std::vector<uint8_t> frame(640 * 480 * 3 / 2);
    for (int i = 0; i < 40; ++i) {
      if (capture->Read(frame.data()) != S_OK) read_failed = true;
    }
  });
  bool rates_ok = true;
  for (int i = 0; i < 20; ++i) {
    bool reachable = false;
    if (capture->SetRate(i % 2 ? 15 : 30, &reachable) != S_OK) rates_ok = false;
  }
  reader.join();
  Expect(rates_ok && !read_failed && ScriptedCapture::rate_calls == 20 &&
             !ScriptedCapture::overlapped,
         "rate: rate changes and reads from two threads are serialized on the host capture");
  capture.reset();
}

void SetRateRequiresAdmission() {
  UseScriptedHost(k30Fps);
  ProductionHost host;
  HRESULT hr = E_FAIL;
  auto capture = OpenThroughBroker(WebcamWithRates().id, &hr);
  if (!capture) {
    Expect(false, "rate: open before revocation", Hex(hr));
    return;
  }
  host_authorized = false;
  bool reachable = false;
  hr = capture->SetRate(15, &reachable);
  Expect(FAILED(hr) && ScriptedCapture::rate_calls == 0,
         "rate: a revoked camera grant stops SetRate before it reaches the device", Hex(hr));
  capture.reset();
  host_authorized = true;
}

// The grant is revoked while the device changes its rate: the host's check after the
// change must end the session, so the guest never adopts a rate or an answer from a
// session that lost its grant, and the camera stops delivering.
void SetRateRevokedDuringTheChange() {
  UseScriptedHost(k30Fps);
  ScriptedCapture::script() = {S_OK, true, k15Fps};
  ScriptedCapture::during_rate = [] { host_authorized = false; };
  ProductionHost host;
  HRESULT hr = E_FAIL;
  auto capture = OpenThroughBroker(WebcamWithRates().id, &hr);
  if (!capture) {
    Expect(false, "rate: open before a revocation during SetRate", Hex(hr));
    host_authorized = true;
    return;
  }
  bool reachable = false;
  hr = capture->SetRate(15, &reachable);
  const bool reached_device = ScriptedCapture::rate_calls == 1;
  std::vector<uint8_t> frame(static_cast<size_t>(capture->width) * capture->height * 3 / 2);
  const HRESULT read = capture->Read(frame.data());
  Expect(reached_device && FAILED(hr) && capture->frame_duration_ns == k30Fps,
         "rate: a grant revoked during SetRate fails it and the guest keeps the rate it had",
         Hex(hr) + ", " + std::to_string(ScriptedCapture::rate_calls.load()) +
             " device calls, duration " + std::to_string(capture->frame_duration_ns));
  Expect(FAILED(read), "rate: the camera stops delivering after a grant revoked during SetRate",
         Hex(read));
  capture.reset();
  host_authorized = true;
}

// A scripted host answering an open with `reply` after the guest's request; true when the
// guest accepted the reply as an open capture.
bool OpenFromScriptedHost(const Wire& reply, HRESULT* hr) {
  ScriptedHost host([&](HANDLE pipe) {
    uint8_t request[4 + 8 + 4] = {};
    if (!ReadAll(pipe, request, sizeof(request))) return;
    uint32_t id_length = 0;
    std::memcpy(&id_length, request + 12, sizeof(id_length));
    std::vector<uint8_t> rest(id_length + sizeof(gesher::capture_policy::Attribution));
    if (ReadAll(pipe, rest.data(), rest.size()) && reply.SendTo(pipe)) AwaitPeerClose(pipe);
  });
  // Closed here, before the scripted host waits for the guest to hang up.
  return OpenThroughBroker(WebcamWithRates().id, hr) != nullptr;
}

void GuestRefusesMalformedOpenReply() {
  constexpr HRESULT kOpenMfDevice = MAKE_HRESULT(SEVERITY_SUCCESS, FACILITY_ITF, 0x200);
  HRESULT hr = S_OK;
  Wire negative;
  negative.Put(kProtocolVersion).Put(kOpenMfDevice).Put(int32_t{640}).Put(int32_t{480});
  negative.Put(int64_t{-1});
  const bool opened = OpenFromScriptedHost(negative, &hr);
  Expect(!opened && FAILED(hr), "open: a negative frame duration in the reply is refused",
         Hex(hr));
}

// A host of this version never answers S_OK, which carries no capture backend: the guest
// refuses it, while the same reply with a backend value is accepted (the control).
void GuestRefusesAnOpenReplyWithoutABackend() {
  constexpr HRESULT kOpenMfDevice = MAKE_HRESULT(SEVERITY_SUCCESS, FACILITY_ITF, 0x200);
  const auto reply = [](HRESULT result) {
    Wire wire;
    wire.Put(kProtocolVersion).Put(result).Put(int32_t{640}).Put(int32_t{480}).Put(k30Fps);
    return wire;
  };
  HRESULT hr = S_OK;
  const bool control = OpenFromScriptedHost(reply(kOpenMfDevice), &hr);
  Expect(control && hr == S_OK, "open: a reply naming its capture backend is accepted (control)",
         Hex(hr));
  hr = S_OK;
  const bool opened = OpenFromScriptedHost(reply(S_OK), &hr);
  Expect(!opened && hr == E_UNEXPECTED, "open: a reply without a capture backend (S_OK) is refused",
         Hex(hr));
}

void GuestRefusesVersionOneOpenReply() {
  // A version-1 host refuses a version-2 request (its version reads as a width) and
  // answers with a bare OpenReply.
  ScriptedHost host([](HANDLE pipe) {
    Wire reply;
    reply.Put(E_INVALIDARG).Put(int32_t{0}).Put(int32_t{0});
    if (reply.SendTo(pipe)) AwaitPeerClose(pipe);
  });
  HRESULT hr = S_OK;
  auto capture = OpenThroughBroker(WebcamWithRates().id, &hr);
  Expect(!capture && hr == HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH),
         "version: the guest refuses a version-1 host's open reply (ERROR_REVISION_MISMATCH)",
         Hex(hr));
}

void HostRefusesVersionOneOpenRequest() {
  UseScriptedHost(k30Fps);
  PipePair pair = CreatePipePair();
  std::thread server([host = pair.host] {
    camera::ServeBrokeredCamera(
        host, false, [] { return true; },
        [](const gesher::capture_policy::Attribution&) { return true; }, [] { return true; },
        [] { return true; }, true);
    CloseHandle(host);
  });
  // A version-1 guest's open request: the size first.
  const std::string id = WebcamWithRates().id;
  gesher::capture_policy::Attribution attribution;
  Wire request;
  request.Put(int32_t{640}).Put(int32_t{480}).Text(id).Put(attribution);
  uint32_t answer = 0;
  const bool sent = request.SendTo(pair.guest);
  const bool answered = sent && ReadAll(pair.guest, &answer, sizeof(answer));
  AwaitPeerClose(pair.guest);
  server.join();
  CloseHandle(pair.guest);
  Expect(sent && host_opens == 0 && (!answered || answer == kProtocolVersion),
         "version: the host refuses a version-1 open request without opening the camera",
         std::to_string(host_opens.load()) + " opens, first word " + Hex(static_cast<HRESULT>(answer)));
}

}  // namespace

int main() {
  ListCarriesRates();
  ListKeepsRatesWithTheirSizes();
  GuestValidatesRates();
  GuestRefusesVersionOneList();
  OpenReportsConfiguredRate();
  SetRateReachesHostCapture();
  SetRateIsSerializedWithReads();
  SetRateRequiresAdmission();
  SetRateRevokedDuringTheChange();
  GuestRefusesMalformedOpenReply();
  GuestRefusesAnOpenReplyWithoutABackend();
  GuestRefusesVersionOneOpenReply();
  HostRefusesVersionOneOpenRequest();
  std::printf("%s: %d failed\n", failures ? "FAIL camera broker rates" : "PASS camera broker rates",
              failures);
  return failures ? 1 : 0;
}
