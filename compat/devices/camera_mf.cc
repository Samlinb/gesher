// Gesher (devices track): cameras over Media Foundation, and the
// GESHER_CAMERA_TEST camera (camera_mf.h).

// Media Foundation's headers use GDI's types.
#undef NOGDI
#include "camera_mf.h"

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <mutex>

namespace gesher::devices::camera {

namespace {

// The GUIDs used, as the Windows SDK defines them (not taken from mfuuid).
constexpr GUID kDevSourceType = {0xc60ac5fe, 0x252a, 0x478f,
                                 {0xa0, 0xef, 0xbc, 0x8f, 0xa5, 0xf7, 0xca, 0xd3}};
constexpr GUID kDevSourceVidcap = {0x8ac3587a, 0x4ae7, 0x42d8,
                                   {0x99, 0xe0, 0x0a, 0x60, 0x13, 0xee, 0xf9, 0x0f}};
constexpr GUID kDevSourceFriendlyName = {0x60d0e559, 0x52f8, 0x4fa2,
                                         {0xbb, 0xce, 0xac, 0xdb, 0x34, 0xa8, 0xec, 0x01}};
constexpr GUID kDevSourceSymbolicLink = {0x58f0aad8, 0x22bf, 0x4f8a,
                                         {0xbb, 0x3d, 0xd2, 0xc4, 0x97, 0x8c, 0x6e, 0x2f}};
// MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING: conversions between YUV
// formats (YUY2 to NV12, as webcams offer YUY2) and resizing, not only to RGB32.
constexpr GUID kReaderVideoProcessing = {0x0f81da2c, 0xb537, 0x4672,
                                         {0xa8, 0xb2, 0xa6, 0x81, 0xb1, 0x73, 0x07, 0xa3}};
constexpr GUID kMtMajorType = {0x48eba18e, 0xf8c9, 0x4687,
                               {0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f}};
constexpr GUID kMtSubtype = {0xf7e34c9a, 0x42e8, 0x4714,
                             {0xb7, 0x4b, 0xcb, 0x29, 0xd7, 0x2c, 0x35, 0xe5}};
constexpr GUID kMtFrameSize = {0x1652c33d, 0xd6b2, 0x4012,
                               {0xb8, 0x34, 0x72, 0x03, 0x08, 0x49, 0xa3, 0x7d}};
// MF_MT_FRAME_RATE: the type's frame rate, numerator << 32 | denominator.
constexpr GUID kMtFrameRate = {0xc459a2e8, 0x3d2c, 0x4e44,
                               {0xb1, 0x32, 0xfe, 0xe5, 0x15, 0x6c, 0x7b, 0xb0}};
// MF_MT_INTERLACE_MODE (MFVideoInterlaceMode).
constexpr GUID kMtInterlaceMode = {0xe2724bb8, 0xe676, 0x4806,
                                   {0xb4, 0xb2, 0xa8, 0xd6, 0xef, 0xb4, 0x4c, 0xcd}};
constexpr GUID kMediaTypeVideo = {0x73646976, 0x0000, 0x0010,
                                  {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
constexpr GUID kVideoFormatNv12 = {0x3231564e, 0x0000, 0x0010,
                                   {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
constexpr DWORD kFirstVideoStream = 0xFFFFFFFC;  // MF_SOURCE_READER_FIRST_VIDEO_STREAM
constexpr ULONG kMfVersion = 0x00020070;         // MF_VERSION
constexpr DWORD kStartupLite = 1;                // MFSTARTUP_LITE


// IAMCameraControl (strmif.h), which Media Foundation's video capture source
// answers to QueryInterface: the driver's camera controls (usbvideo.sys maps
// CameraControl_Focus to UVC's Focus (Absolute) and Focus, Auto controls).
// Declared here, as the GUIDs above are, rather than through strmif.h.
constexpr GUID kIidCameraControl = {0xc6e13370, 0x30ac, 0x11d0,
                                    {0xa1, 0x8c, 0x00, 0xa0, 0xc9, 0x11, 0x89, 0x56}};
struct AmCameraControl : public IUnknown {
  virtual HRESULT STDMETHODCALLTYPE GetRange(LONG property, LONG* min, LONG* max, LONG* step,
                                             LONG* default_value, LONG* flags) = 0;
  virtual HRESULT STDMETHODCALLTYPE Set(LONG property, LONG value, LONG flags) = 0;
  virtual HRESULT STDMETHODCALLTYPE Get(LONG property, LONG* value, LONG* flags) = 0;
};
constexpr LONG kCameraControlFocus = 6;  // CameraControl_Focus
constexpr LONG kCameraControlAuto = 1;   // CameraControl_Flags_Auto
constexpr LONG kCameraControlManual = 2; // CameraControl_Flags_Manual

AmCameraControl* CameraControlOf(IMFMediaSource* source) {
  AmCameraControl* control = nullptr;
  if (source == nullptr ||
      FAILED(source->QueryInterface(kIidCameraControl, reinterpret_cast<void**>(&control)))) {
    return nullptr;
  }
  return control;
}

// Whether the device's focus really runs automatically and can be locked: the
// driver's focus control reports both the automatic and the manual flag over a
// range of lens positions. A fixed-focus camera has no focus control (or only
// a manual one), and keeps Android's fixed-focus description.
bool HasAutofocus(IMFMediaSource* source) {
  AmCameraControl* control = CameraControlOf(source);
  if (control == nullptr) return false;
  LONG min = 0, max = 0, step = 0, def = 0, caps = 0;
  HRESULT hr = control->GetRange(kCameraControlFocus, &min, &max, &step, &def, &caps);
  control->Release();
  return SUCCEEDED(hr) && (caps & kCameraControlAuto) != 0 &&
         (caps & kCameraControlManual) != 0 && max > min;
}

struct Api {
  HRESULT(WINAPI* MFStartup)(ULONG version, DWORD flags) = nullptr;
  HRESULT(WINAPI* MFCreateAttributes)(IMFAttributes** attributes, UINT32 size) = nullptr;
  HRESULT(WINAPI* MFCreateMediaType)(IMFMediaType** type) = nullptr;
  HRESULT(WINAPI* MFEnumDeviceSources)(IMFAttributes* attributes, IMFActivate*** sources,
                                       UINT32* count) = nullptr;
  HRESULT(WINAPI* MFCreateSourceReaderFromMediaSource)(IMFMediaSource* source,
                                                       IMFAttributes* attributes,
                                                       IMFSourceReader** reader) = nullptr;
  // The test camera's media source (TestSource).
  HRESULT(WINAPI* MFCreateEventQueue)(IMFMediaEventQueue** queue) = nullptr;
  HRESULT(WINAPI* MFCreateStreamDescriptor)(DWORD id, DWORD count, IMFMediaType** types,
                                            IMFStreamDescriptor** descriptor) = nullptr;
  HRESULT(WINAPI* MFCreatePresentationDescriptor)(DWORD count, IMFStreamDescriptor** streams,
                                                  IMFPresentationDescriptor** pd) = nullptr;
  HRESULT(WINAPI* MFCreateSample)(IMFSample** sample) = nullptr;
  HRESULT(WINAPI* MFCreateMemoryBuffer)(DWORD max, IMFMediaBuffer** buffer) = nullptr;
  HRESULT startup = E_NOTIMPL;
  std::string missing;
};

template <typename F>
void Find(HMODULE module, const char* name, F& f, std::string* missing) {
  f = module != nullptr ? reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(module, name)))
                        : nullptr;
  if (f == nullptr) {
    if (!missing->empty()) *missing += ", ";
    *missing += name;
  }
}

const Api& GetApi() {
  static Api api;
  static std::once_flag once;
  std::call_once(once, [] {
    HMODULE mfplat = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE mf = LoadLibraryExW(L"mf.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE mfreadwrite = LoadLibraryExW(L"mfreadwrite.dll", nullptr,
                                         LOAD_LIBRARY_SEARCH_SYSTEM32);
    Find(mfplat, "MFStartup", api.MFStartup, &api.missing);
    Find(mfplat, "MFCreateAttributes", api.MFCreateAttributes, &api.missing);
    Find(mfplat, "MFCreateMediaType", api.MFCreateMediaType, &api.missing);
    Find(mf, "MFEnumDeviceSources", api.MFEnumDeviceSources, &api.missing);
    Find(mfreadwrite, "MFCreateSourceReaderFromMediaSource",
         api.MFCreateSourceReaderFromMediaSource, &api.missing);
    Find(mfplat, "MFCreateEventQueue", api.MFCreateEventQueue, &api.missing);
    Find(mfplat, "MFCreateStreamDescriptor", api.MFCreateStreamDescriptor, &api.missing);
    Find(mfplat, "MFCreatePresentationDescriptor", api.MFCreatePresentationDescriptor,
         &api.missing);
    Find(mfplat, "MFCreateSample", api.MFCreateSample, &api.missing);
    Find(mfplat, "MFCreateMemoryBuffer", api.MFCreateMemoryBuffer, &api.missing);
    if (api.missing.empty()) api.startup = api.MFStartup(kMfVersion, kStartupLite);
  });
  return api;
}

// COM on this thread (multithreaded), once.
void EnsureCom() {
#ifdef GESHER_CAMERA_BROKER_HOST
  struct ComApartment {
    HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComApartment() { if (SUCCEEDED(result)) CoUninitialize(); }
  };
  static thread_local ComApartment com;
  (void)com;
#else
  thread_local bool done = [] {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    return true;
  }();
  (void)done;
#endif
}

template <typename T>
void SafeRelease(T*& p) {
  if (p != nullptr) {
    p->Release();
    p = nullptr;
  }
}

std::string Utf8(const wchar_t* s) {
  if (s == nullptr) return std::string();
  int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
  std::string out(n > 0 ? n - 1 : 0, '\0');
  if (n > 1) WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
  return out;
}

std::string Hr(HRESULT hr) {
  char buf[32];
  snprintf(buf, sizeof(buf), "HRESULT 0x%08lX", static_cast<unsigned long>(hr));
  return buf;
}

// The capture devices' activation objects (the caller releases them and the array).
HRESULT EnumDevices(IMFActivate*** devices, UINT32* count) {
  const Api& api = GetApi();
  *devices = nullptr;
  *count = 0;
  if (!api.missing.empty()) return E_NOTIMPL;
  if (FAILED(api.startup)) return api.startup;
  EnsureCom();
  IMFAttributes* attributes = nullptr;
  HRESULT hr = api.MFCreateAttributes(&attributes, 1);
  if (SUCCEEDED(hr)) hr = attributes->SetGUID(kDevSourceType, kDevSourceVidcap);
  if (SUCCEEDED(hr)) hr = api.MFEnumDeviceSources(attributes, devices, count);
  SafeRelease(attributes);
  return hr;
}

void FreeDevices(IMFActivate** devices, UINT32 count) {
  for (UINT32 i = 0; i < count; ++i) SafeRelease(devices[i]);
  CoTaskMemFree(devices);
}

// A source reader over a media source, with video processing (NV12 out); on
// failure the source is shut down and released.
HRESULT NewReaderFor(IMFMediaSource** source, IMFSourceReader** reader,
                     IMFSourceReaderCallback* callback = nullptr) {
  const Api& api = GetApi();
  *reader = nullptr;
  IMFAttributes* attributes = nullptr;
  HRESULT hr = api.MFCreateAttributes(&attributes, callback == nullptr ? 1 : 2);
  if (SUCCEEDED(hr)) hr = attributes->SetUINT32(kReaderVideoProcessing, TRUE);
#ifdef GESHER_CAMERA_BROKER_HOST
  if (SUCCEEDED(hr) && callback != nullptr) {
    hr = attributes->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, callback);
  }
#endif
  if (SUCCEEDED(hr)) hr = api.MFCreateSourceReaderFromMediaSource(*source, attributes, reader);
  SafeRelease(attributes);
  if (FAILED(hr)) {
    (*source)->Shutdown();
    SafeRelease(*source);
  }
  return hr;
}

// A source reader over a device's media source.
HRESULT NewReader(IMFActivate* device, IMFMediaSource** source, IMFSourceReader** reader,
                  IMFSourceReaderCallback* callback = nullptr) {
  *source = nullptr;
  *reader = nullptr;
  HRESULT hr = device->ActivateObject(__uuidof(IMFMediaSource), reinterpret_cast<void**>(source));
  if (FAILED(hr)) return hr;
  return NewReaderFor(source, reader, callback);
}

// One frame size the device offers and the fastest frame rate it offers at that
// size, over all of its native types (YUY2, NV12, MJPG...): the native type index
// that has it, its rate (rate_num / rate_den frames a second; 0/0 when no type of
// that size states a rate).
struct Mode {
  int width = 0, height = 0;
  UINT32 rate_num = 0, rate_den = 0;
  DWORD type_index = 0;
  bool compressed = false;  // MJPG (decoded by Windows), else an uncompressed format
};

// Whether a / b is faster than c / d (frames a second); 0 / 0 (no rate) is slowest.
bool FasterRate(UINT32 a, UINT32 b, UINT32 c, UINT32 d) {
  if (a == 0 || b == 0) return false;
  if (c == 0 || d == 0) return true;
  return static_cast<UINT64>(a) * d > static_cast<UINT64>(c) * b;
}

// The frame formats a mode is made from: uncompressed YUV/RGB, and MJPG (which webcams
// offer for their faster large modes). Other compressed formats (H.264, HEVC...) and
// interlaced types are not offered: their frames would be a decoder's or deinterlacer's.
// Returns false for a type not used; *compressed: MJPG.
bool UsableType(IMFMediaType* type, bool* compressed) {
  GUID subtype{};
  if (FAILED(type->GetGUID(kMtSubtype, &subtype))) return false;
  // FOURCC subtypes and the D3DFORMAT RGB ones share MFVideoFormat_Base's tail.
  if (memcmp(&subtype.Data2, &kVideoFormatNv12.Data2,
             sizeof(subtype) - sizeof(subtype.Data1)) != 0) {
    return false;
  }
  auto fourcc = [](char a, char b, char c, char d) {
    return static_cast<DWORD>(static_cast<unsigned char>(a)) |
           static_cast<DWORD>(static_cast<unsigned char>(b)) << 8 |
           static_cast<DWORD>(static_cast<unsigned char>(c)) << 16 |
           static_cast<DWORD>(static_cast<unsigned char>(d)) << 24;
  };
  const DWORD code = subtype.Data1;
  *compressed = code == fourcc('M', 'J', 'P', 'G');
  const DWORD uncompressed[] = {
      fourcc('N', 'V', '1', '2'), fourcc('Y', 'U', 'Y', '2'), fourcc('U', 'Y', 'V', 'Y'),
      fourcc('Y', 'V', 'Y', 'U'), fourcc('I', '4', '2', '0'), fourcc('I', 'Y', 'U', 'V'),
      fourcc('Y', 'V', '1', '2'), fourcc('N', 'V', '2', '1'),
      20 /* RGB24 */, 21 /* ARGB32 */, 22 /* RGB32 */};
  bool known = *compressed;
  for (DWORD u : uncompressed) known = known || code == u;
  if (!known) return false;
  UINT32 interlace = 0;
  // MFVideoInterlace_FieldInterleaved* and FieldSingle* (3-6): fields, not frames.
  if (SUCCEEDED(type->GetUINT32(kMtInterlaceMode, &interlace)) && interlace >= 3 &&
      interlace <= 6) {
    return false;
  }
  return true;
}

// Whether `m` is preferred over `o` for the same size: faster, or as fast and
// uncompressed where `o` is MJPG.
bool Preferred(const Mode& m, const Mode& o) {
  if (FasterRate(m.rate_num, m.rate_den, o.rate_num, o.rate_den)) return true;
  if (FasterRate(o.rate_num, o.rate_den, m.rate_num, m.rate_den)) return false;
  return o.compressed && !m.compressed;
}

// Every usable native type (UsableType, an even size), in the device's order.
std::vector<Mode> NativeTypes(IMFSourceReader* reader, HRESULT* first_error = nullptr) {
  std::vector<Mode> types;
  for (DWORD i = 0;; ++i) {
    IMFMediaType* type = nullptr;
    HRESULT hr = reader->GetNativeMediaType(kFirstVideoStream, i, &type);
    if (FAILED(hr)) {
      if (!i && first_error) *first_error = hr;
      break;
    }
    UINT64 packed = 0;
    if (SUCCEEDED(type->GetUINT64(kMtFrameSize, &packed))) {
      Mode m;
      m.width = static_cast<int>(packed >> 32);
      m.height = static_cast<int>(packed & 0xFFFFFFFF);
      m.type_index = i;
      bool usable = UsableType(type, &m.compressed);
      UINT64 rate = 0;
      if (SUCCEEDED(type->GetUINT64(kMtFrameRate, &rate))) {
        m.rate_num = static_cast<UINT32>(rate >> 32);
        m.rate_den = static_cast<UINT32>(rate & 0xFFFFFFFF);
        if (m.rate_num == 0 || m.rate_den == 0) m.rate_num = m.rate_den = 0;
      }
      if (usable && m.width > 0 && m.height > 0 && m.width % 2 == 0 && m.height % 2 == 0) {
        types.push_back(m);
      }
    }
    SafeRelease(type);
  }
  return types;
}

// The device's native modes (each size at its fastest usable type), largest first.
std::vector<Mode> NativeModes(const std::vector<Mode>& types) {
  std::vector<Mode> modes;
  for (const Mode& m : types) {
    auto same = std::find_if(modes.begin(), modes.end(), [&](const Mode& o) {
      return o.width == m.width && o.height == m.height;
    });
    if (same == modes.end()) {
      modes.push_back(m);
    } else if (Preferred(m, *same)) {
      *same = m;
    }
  }
  std::stable_sort(modes.begin(), modes.end(), [](const Mode& a, const Mode& b) {
    return static_cast<int64_t>(a.width) * a.height > static_cast<int64_t>(b.width) * b.height;
  });
  return modes;
}

// A mode's shortest frame duration in nanoseconds (rounded up, so the device never
// delivers faster than reported); 0 when no rate is stated.
int64_t FrameDurationNs(const Mode& m) {
  if (m.rate_num == 0 || m.rate_den == 0) return 0;
  return static_cast<int64_t>(
      (static_cast<UINT64>(m.rate_den) * 1000000000ull + m.rate_num - 1) / m.rate_num);
}

// `m`'s rate as whole frames a second: rounded down, within 0.05 counted as the next
// (29.97 is 30, 7.5 is 7), as CameraService's wholeFps; 0 when no rate is stated.
int WholeFps(const Mode& m) {
  if (m.rate_num == 0 || m.rate_den == 0) return 0;
  return static_cast<int>(static_cast<double>(m.rate_num) / m.rate_den + 0.05);
}

void SetModes(Device* d, IMFSourceReader* reader, HRESULT* first_error = nullptr) {
  const std::vector<Mode> types = NativeTypes(reader, first_error);
  d->sizes.clear();
  d->min_frame_durations_ns.clear();
  d->frame_durations_ns.clear();
  for (const Mode& m : NativeModes(types)) {
    d->sizes.emplace_back(m.width, m.height);
    d->min_frame_durations_ns.push_back(FrameDurationNs(m));
    // Every rate the size is offered at, fastest first.
    std::vector<int64_t> durations;
    for (const Mode& t : types) {
      if (t.width != m.width || t.height != m.height) continue;
      int64_t duration = FrameDurationNs(t);
      if (duration > 0 &&
          std::find(durations.begin(), durations.end(), duration) == durations.end()) {
        durations.push_back(duration);
      }
    }
    std::sort(durations.begin(), durations.end());
    d->frame_durations_ns.push_back(durations);
  }
}

// Of the usable types of `size`, the one for a request whose AE target FPS range
// tops at `max_fps` (AOSP's external camera HAL): the fastest whose whole rate is at
// most `max_fps`, an uncompressed one at equal rates; when every type is faster, the
// slowest (*reachable false). Returns false when the size has no usable type.
bool ChooseRate(const std::vector<Mode>& types, int width, int height, int max_fps,
                Mode* out, bool* reachable) {
  bool found = false, found_slow = false;
  Mode best, slowest;
  for (const Mode& t : types) {
    if (t.width != width || t.height != height) continue;
    if (!found_slow || FasterRate(slowest.rate_num, slowest.rate_den, t.rate_num, t.rate_den) ||
        (!FasterRate(t.rate_num, t.rate_den, slowest.rate_num, slowest.rate_den) &&
         slowest.compressed && !t.compressed)) {
      slowest = t;
      found_slow = true;
    }
    if (WholeFps(t) > max_fps && max_fps > 0) continue;
    if (!found || Preferred(t, best)) {
      best = t;
      found = true;
    }
  }
  if (!found_slow) return false;
  *reachable = found;
  *out = found ? best : slowest;
  return true;
}

bool TestCameraWanted() {
  const char* test = getenv("GESHER_CAMERA_TEST");
  return test != nullptr && *test != '\0' && *test != '0';
}

// --- the test camera's picture -----------------------------------------------------------

// Frame `frame` of the test picture as YUY2 (Y0 U Y1 V): Y = x + y, gray chroma,
// with a bright 32-pixel square moving across rows 0..31, so frames differ
// while row 100 stays known.
void TestPictureYuy2(uint8_t* out, int width, int height, int frame) {
  int square = (frame * 8) % std::max(width - 32, 1);
  for (int y = 0; y < height; ++y) {
    uint8_t* row = out + static_cast<size_t>(y) * width * 2;
    for (int x = 0; x < width; ++x) {
      bool bright = y < 32 && x >= square && x < square + 32;
      row[x * 2] = bright ? 235 : static_cast<uint8_t>(x + y);
      row[x * 2 + 1] = 128;
    }
  }
}

// The same picture as NV12 (the frames of TestCapture, without Media Foundation).
void TestPictureNv12(uint8_t* nv12, int width, int height, int frame) {
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) nv12[y * width + x] = static_cast<uint8_t>(x + y);
  }
  int square = (frame * 8) % std::max(width - 32, 1);
  for (int y = 0; y < 32 && y < height; ++y) {
    memset(nv12 + y * width + square, 235, std::min(32, width - square));
  }
  memset(nv12 + static_cast<size_t>(width) * height, 128, static_cast<size_t>(width) * height / 2);
}

// --- the test camera as a Media Foundation source ----------------------------------------
//
// A live IMFMediaSource with one video stream offering YUY2 at 640x480 and
// 320x240 (as many webcams offer YUY2), read like a capture device: the same
// IMFSourceReader, its video processing (YUY2 to NV12) and MfCapture's sample
// copying as the PC's cameras. What it does not exercise: device enumeration
// (MFEnumDeviceSources finds no device to activate on the CI runners) and the
// Frame Server / driver below a real camera's source.

constexpr GUID kMtDefaultStride = {0x644b4e48, 0x1e02, 0x4516,
                                   {0xb0, 0xeb, 0xc0, 0x1c, 0xa9, 0xd4, 0x9a, 0xc6}};
constexpr GUID kMtAllSamplesIndependent = {0xc9173739, 0x5e56, 0x461c,
                                           {0xb7, 0x13, 0x46, 0xfb, 0x99, 0x5c, 0xb9, 0x5f}};
constexpr GUID kMtPixelAspectRatio = {0xc6376a1e, 0x8d0a, 0x4027,
                                      {0xbe, 0x45, 0x6d, 0x9a, 0x0a, 0xd3, 0x9b, 0xb6}};
constexpr GUID kVideoFormatYuy2 = {0x32595559, 0x0000, 0x0010,
                                   {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
constexpr GUID kSampleToken = {0x8294da66, 0xf328, 0x4805,
                               {0xb5, 0x51, 0x00, 0xde, 0xb4, 0xc5, 0x7a, 0x61}};
constexpr HRESULT kShutdown = static_cast<HRESULT>(0xC00D3E85);  // MF_E_SHUTDOWN
constexpr LONGLONG kFrameTime = 333333;                           // 100 ns units, 30 a second
// The test camera's rate (its types' MF_MT_FRAME_RATE, 30/1), as a frame duration.
constexpr int64_t kTestFrameDurationNs = 33333334;

HRESULT NewYuy2Type(int width, int height, IMFMediaType** out) {
  IMFMediaType* type = nullptr;
  HRESULT hr = GetApi().MFCreateMediaType(&type);
  if (SUCCEEDED(hr)) hr = type->SetGUID(kMtMajorType, kMediaTypeVideo);
  if (SUCCEEDED(hr)) hr = type->SetGUID(kMtSubtype, kVideoFormatYuy2);
  if (SUCCEEDED(hr)) {
    hr = type->SetUINT64(kMtFrameSize, (static_cast<UINT64>(width) << 32) | height);
  }
  if (SUCCEEDED(hr)) hr = type->SetUINT64(kMtFrameRate, (UINT64{30} << 32) | 1);
  if (SUCCEEDED(hr)) hr = type->SetUINT64(kMtPixelAspectRatio, (UINT64{1} << 32) | 1);
  if (SUCCEEDED(hr)) hr = type->SetUINT32(kMtInterlaceMode, 2);  // MFVideoInterlace_Progressive
  if (SUCCEEDED(hr)) hr = type->SetUINT32(kMtDefaultStride, static_cast<UINT32>(width * 2));
  if (SUCCEEDED(hr)) hr = type->SetUINT32(kMtAllSamplesIndependent, TRUE);
  if (FAILED(hr)) {
    SafeRelease(type);
    return hr;
  }
  *out = type;
  return S_OK;
}

class TestSource;

class TestStream final : public IMFMediaStream {
 public:
  TestStream(TestSource* source, IMFStreamDescriptor* sd, IMFMediaEventQueue* queue)
      : source_(source), sd_(sd), queue_(queue) {
    sd_->AddRef();
  }

  // IUnknown
  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (out == nullptr) return E_POINTER;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFMediaEventGenerator) ||
        iid == __uuidof(IMFMediaStream)) {
      *out = static_cast<IMFMediaStream*>(this);
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs_); }
  STDMETHODIMP_(ULONG) Release() override {
    ULONG n = InterlockedDecrement(&refs_);
    if (n == 0) delete this;
    return n;
  }

  // IMFMediaEventGenerator
  STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** event) override {
    IMFMediaEventQueue* queue = Queue();
    if (queue == nullptr) return kShutdown;
    HRESULT hr = queue->GetEvent(flags, event);
    queue->Release();
    return hr;
  }
  STDMETHODIMP BeginGetEvent(IMFAsyncCallback* callback, IUnknown* state) override {
    std::lock_guard<std::mutex> lock(mu_);
    return queue_ != nullptr ? queue_->BeginGetEvent(callback, state) : kShutdown;
  }
  STDMETHODIMP EndGetEvent(IMFAsyncResult* result, IMFMediaEvent** event) override {
    std::lock_guard<std::mutex> lock(mu_);
    return queue_ != nullptr ? queue_->EndGetEvent(result, event) : kShutdown;
  }
  STDMETHODIMP QueueEvent(MediaEventType type, REFGUID ext, HRESULT status,
                          const PROPVARIANT* value) override {
    std::lock_guard<std::mutex> lock(mu_);
    return queue_ != nullptr ? queue_->QueueEventParamVar(type, ext, status, value) : kShutdown;
  }

  // IMFMediaStream
  STDMETHODIMP GetMediaSource(IMFMediaSource** source) override;
  STDMETHODIMP GetStreamDescriptor(IMFStreamDescriptor** sd) override {
    std::lock_guard<std::mutex> lock(mu_);
    if (queue_ == nullptr) return kShutdown;
    *sd = sd_;
    sd_->AddRef();
    return S_OK;
  }
  STDMETHODIMP RequestSample(IUnknown* token) override {
    std::lock_guard<std::mutex> lock(mu_);
    if (queue_ == nullptr) return kShutdown;
    if (!started_) return static_cast<HRESULT>(0xC00D36B2);  // MF_E_INVALIDREQUEST
    // The current type (the reader picks one of the offered sizes).
    int width = 640, height = 480;
    IMFMediaTypeHandler* handler = nullptr;
    if (SUCCEEDED(sd_->GetMediaTypeHandler(&handler))) {
      IMFMediaType* type = nullptr;
      if (SUCCEEDED(handler->GetCurrentMediaType(&type))) {
        UINT64 packed = 0;
        if (SUCCEEDED(type->GetUINT64(kMtFrameSize, &packed))) {
          width = static_cast<int>(packed >> 32);
          height = static_cast<int>(packed & 0xFFFFFFFF);
        }
        type->Release();
      }
      handler->Release();
    }
    const Api& api = GetApi();
    DWORD bytes = static_cast<DWORD>(width) * height * 2;
    IMFMediaBuffer* buffer = nullptr;
    IMFSample* sample = nullptr;
    HRESULT hr = api.MFCreateMemoryBuffer(bytes, &buffer);
    BYTE* data = nullptr;
    if (SUCCEEDED(hr)) hr = buffer->Lock(&data, nullptr, nullptr);
    if (SUCCEEDED(hr)) {
      TestPictureYuy2(data, width, height, frame_++);
      buffer->Unlock();
      hr = buffer->SetCurrentLength(bytes);
    }
    if (SUCCEEDED(hr)) hr = api.MFCreateSample(&sample);
    if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer);
    if (SUCCEEDED(hr)) hr = sample->SetSampleTime(time_);
    if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(kFrameTime);
    if (SUCCEEDED(hr) && token != nullptr) hr = sample->SetUnknown(kSampleToken, token);
    time_ += kFrameTime;
    if (SUCCEEDED(hr)) hr = queue_->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK, sample);
    SafeRelease(sample);
    SafeRelease(buffer);
    return hr;
  }

  // From the source.
  HRESULT Started(const PROPVARIANT* start) {
    std::lock_guard<std::mutex> lock(mu_);
    if (queue_ == nullptr) return kShutdown;
    started_ = true;
    return queue_->QueueEventParamVar(MEStreamStarted, GUID_NULL, S_OK, start);
  }
  HRESULT Stopped() {
    std::lock_guard<std::mutex> lock(mu_);
    if (queue_ == nullptr) return kShutdown;
    started_ = false;
    return queue_->QueueEventParamVar(MEStreamStopped, GUID_NULL, S_OK, nullptr);
  }
  void Shutdown() {
    IMFMediaEventQueue* queue;
    {
      std::lock_guard<std::mutex> lock(mu_);
      queue = queue_;
      queue_ = nullptr;
      source_ = nullptr;
    }
    if (queue != nullptr) {
      queue->Shutdown();
      queue->Release();
    }
  }

 private:
  ~TestStream() { SafeRelease(sd_); }
  IMFMediaEventQueue* Queue() {
    std::lock_guard<std::mutex> lock(mu_);
    if (queue_ != nullptr) queue_->AddRef();
    return queue_;
  }

  LONG refs_ = 1;
  std::mutex mu_;
  TestSource* source_;  // not a reference: the source owns the stream
  IMFStreamDescriptor* sd_;
  IMFMediaEventQueue* queue_;
  bool started_ = false;
  int frame_ = 0;
  LONGLONG time_ = 0;
};

class TestSource final : public IMFMediaSource {
 public:
  static HRESULT Create(IMFMediaSource** out) {
    const Api& api = GetApi();
    *out = nullptr;
    IMFMediaType* types[2] = {nullptr, nullptr};
    IMFStreamDescriptor* sd = nullptr;
    IMFPresentationDescriptor* pd = nullptr;
    IMFMediaEventQueue* queue = nullptr;
    IMFMediaEventQueue* streamQueue = nullptr;
    IMFMediaTypeHandler* handler = nullptr;
    HRESULT hr = NewYuy2Type(640, 480, &types[0]);
    if (SUCCEEDED(hr)) hr = NewYuy2Type(320, 240, &types[1]);
    if (SUCCEEDED(hr)) hr = api.MFCreateStreamDescriptor(0, 2, types, &sd);
    if (SUCCEEDED(hr)) hr = sd->GetMediaTypeHandler(&handler);
    if (SUCCEEDED(hr)) hr = handler->SetCurrentMediaType(types[0]);
    if (SUCCEEDED(hr)) hr = api.MFCreatePresentationDescriptor(1, &sd, &pd);
    if (SUCCEEDED(hr)) hr = pd->SelectStream(0);
    if (SUCCEEDED(hr)) hr = api.MFCreateEventQueue(&queue);
    if (SUCCEEDED(hr)) hr = api.MFCreateEventQueue(&streamQueue);
    if (SUCCEEDED(hr)) {
      TestSource* source = new TestSource(pd, queue);
      source->stream_ = new TestStream(source, sd, streamQueue);
      pd = nullptr;
      queue = streamQueue = nullptr;
      *out = source;
    }
    SafeRelease(handler);
    SafeRelease(queue);
    SafeRelease(streamQueue);
    SafeRelease(pd);
    SafeRelease(sd);
    SafeRelease(types[0]);
    SafeRelease(types[1]);
    return hr;
  }

  // IUnknown
  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (out == nullptr) return E_POINTER;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFMediaEventGenerator) ||
        iid == __uuidof(IMFMediaSource)) {
      *out = static_cast<IMFMediaSource*>(this);
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs_); }
  STDMETHODIMP_(ULONG) Release() override {
    ULONG n = InterlockedDecrement(&refs_);
    if (n == 0) delete this;
    return n;
  }

  // IMFMediaEventGenerator
  STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** event) override {
    IMFMediaEventQueue* queue = nullptr;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (queue_ == nullptr) return kShutdown;
      queue = queue_;
      queue->AddRef();
    }
    HRESULT hr = queue->GetEvent(flags, event);  // may block: not under the lock
    queue->Release();
    return hr;
  }
  STDMETHODIMP BeginGetEvent(IMFAsyncCallback* callback, IUnknown* state) override {
    std::lock_guard<std::mutex> lock(mu_);
    return queue_ != nullptr ? queue_->BeginGetEvent(callback, state) : kShutdown;
  }
  STDMETHODIMP EndGetEvent(IMFAsyncResult* result, IMFMediaEvent** event) override {
    std::lock_guard<std::mutex> lock(mu_);
    return queue_ != nullptr ? queue_->EndGetEvent(result, event) : kShutdown;
  }
  STDMETHODIMP QueueEvent(MediaEventType type, REFGUID ext, HRESULT status,
                          const PROPVARIANT* value) override {
    std::lock_guard<std::mutex> lock(mu_);
    return queue_ != nullptr ? queue_->QueueEventParamVar(type, ext, status, value) : kShutdown;
  }

  // IMFMediaSource
  STDMETHODIMP GetCharacteristics(DWORD* characteristics) override {
    std::lock_guard<std::mutex> lock(mu_);
    if (queue_ == nullptr) return kShutdown;
    *characteristics = MFMEDIASOURCE_IS_LIVE;
    return S_OK;
  }
  STDMETHODIMP CreatePresentationDescriptor(IMFPresentationDescriptor** pd) override {
    std::lock_guard<std::mutex> lock(mu_);
    if (queue_ == nullptr) return kShutdown;
    return pd_->Clone(pd);
  }
  STDMETHODIMP Start(IMFPresentationDescriptor* pd, const GUID* timeFormat,
                     const PROPVARIANT* start) override {
    std::lock_guard<std::mutex> lock(mu_);
    if (queue_ == nullptr) return kShutdown;
    if (timeFormat != nullptr && *timeFormat != GUID_NULL) {
      return static_cast<HRESULT>(0xC00D3E89);  // MF_E_UNSUPPORTED_TIME_FORMAT
    }
    BOOL selected = FALSE;
    IMFStreamDescriptor* sd = nullptr;
    HRESULT hr = pd != nullptr ? pd->GetStreamDescriptorByIndex(0, &selected, &sd) : E_INVALIDARG;
    SafeRelease(sd);
    if (FAILED(hr)) return hr;
    if (selected) {
      hr = queue_->QueueEventParamUnk(announced_ ? MEUpdatedStream : MENewStream, GUID_NULL,
                                      S_OK, stream_);
      announced_ = true;
      if (SUCCEEDED(hr)) hr = stream_->Started(start);
    }
    if (SUCCEEDED(hr)) hr = queue_->QueueEventParamVar(MESourceStarted, GUID_NULL, S_OK, start);
    return hr;
  }
  STDMETHODIMP Stop() override {
    std::lock_guard<std::mutex> lock(mu_);
    if (queue_ == nullptr) return kShutdown;
    HRESULT hr = stream_->Stopped();
    if (SUCCEEDED(hr)) hr = queue_->QueueEventParamVar(MESourceStopped, GUID_NULL, S_OK, nullptr);
    return hr;
  }
  STDMETHODIMP Pause() override {
    // A live source does not pause (as cameras' sources).
    std::lock_guard<std::mutex> lock(mu_);
    if (queue_ == nullptr) return kShutdown;
    return static_cast<HRESULT>(0xC00D3E82);  // MF_E_INVALID_STATE_TRANSITION
  }
  STDMETHODIMP Shutdown() override {
    IMFMediaEventQueue* queue;
    TestStream* stream;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (queue_ == nullptr) return kShutdown;
      queue = queue_;
      queue_ = nullptr;
      stream = stream_;
      stream_ = nullptr;
    }
    stream->Shutdown();
    stream->Release();
    queue->Shutdown();
    queue->Release();
    return S_OK;
  }

 private:
  TestSource(IMFPresentationDescriptor* pd, IMFMediaEventQueue* queue) : pd_(pd), queue_(queue) {}
  ~TestSource() {
    if (stream_ != nullptr) {
      stream_->Shutdown();
      stream_->Release();
    }
    SafeRelease(queue_);
    SafeRelease(pd_);
  }

  LONG refs_ = 1;
  std::mutex mu_;
  IMFPresentationDescriptor* pd_;
  IMFMediaEventQueue* queue_;
  TestStream* stream_ = nullptr;
  bool announced_ = false;
};

STDMETHODIMP TestStream::GetMediaSource(IMFMediaSource** source) {
  std::lock_guard<std::mutex> lock(mu_);
  if (queue_ == nullptr || source_ == nullptr) return kShutdown;
  *source = source_;
  source_->AddRef();
  return S_OK;
}

// A source reader over the test camera's media source; with `why` what failed.
HRESULT NewTestReader(IMFMediaSource** source, IMFSourceReader** reader) {
  *source = nullptr;
  *reader = nullptr;
  const Api& api = GetApi();
  if (!api.missing.empty()) return E_NOTIMPL;
  if (FAILED(api.startup)) return api.startup;
  EnsureCom();
  HRESULT hr = TestSource::Create(source);
  if (FAILED(hr)) return hr;
  return NewReaderFor(source, reader);
}

bool TransientProbeFailure(HRESULT error) {
  return error == HRESULT_FROM_WIN32(ERROR_BUSY) || error == HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION) ||
         error == HRESULT_FROM_WIN32(ERROR_NOT_READY) || error == E_PENDING ||
         error == HRESULT_FROM_WIN32(ERROR_RETRY) || error == MF_E_VIDEO_RECORDING_DEVICE_PREEMPTED ||
         error == MF_E_HW_MFT_FAILED_START_STREAMING || error == MF_E_NOT_AVAILABLE;
}

std::vector<Device> FindDevices(std::string* status, bool include_test, bool* retry = nullptr) {
  std::vector<Device> list;
  IMFActivate** devices = nullptr;
  UINT32 count = 0;
  HRESULT hr = EnumDevices(&devices, &count);
  if (retry) *retry = SUCCEEDED(hr) && count != 0;
  if (hr == E_NOTIMPL && !GetApi().missing.empty()) {
    *status = "no Media Foundation (missing " + GetApi().missing + ")";
  } else if (FAILED(hr)) {
    *status = "MFEnumDeviceSources failed: " + Hr(hr);
  } else {
    *status = "Media Foundation: " + std::to_string(count) + " video capture device" +
              (count == 1 ? "" : "s");
    for (UINT32 i = 0; i < count; ++i) {
      Device d;
      WCHAR* value = nullptr;
      UINT32 length = 0;
      if (SUCCEEDED(devices[i]->GetAllocatedString(kDevSourceSymbolicLink, &value, &length))) {
        d.id = Utf8(value);
        CoTaskMemFree(value);
      }
      value = nullptr;
      if (SUCCEEDED(devices[i]->GetAllocatedString(kDevSourceFriendlyName, &value, &length))) {
        d.name = Utf8(value);
        CoTaskMemFree(value);
      }
      IMFMediaSource* source = nullptr;
      IMFSourceReader* reader = nullptr;
      HRESULT probe = NewReader(devices[i], &source, &reader);
      const char* stage = "reader";
      if (SUCCEEDED(probe)) {
        stage = "native type";
        SetModes(&d, reader, &probe);
        d.autofocus = HasAutofocus(source);
        SafeRelease(reader);
        source->Shutdown();
        SafeRelease(source);
      }
      devices[i]->ShutdownObject();
      if (d.id.empty() || d.sizes.empty()) {
        // Do not put device paths in diagnostics or exhaust the wire text budget.
        if (status->size() < 1024) {
          *status += "; device " + std::to_string(i) + " ";
          if (d.id.empty()) *status += "missing id";
          else if (FAILED(probe)) *status += std::string(stage) + " " + Hr(probe);
          else *status += "no supported sizes";
        }
        // Re-enumeration probes every device. Only do so if all of the
        // failures are transient. Never repeat a permission denial.
        if (retry && (d.id.empty() || !TransientProbeFailure(probe))) *retry = false;
        continue;
      }
      *status += ", " + d.name + (d.autofocus ? " (autofocus)" : "");
      list.push_back(d);
    }
    FreeDevices(devices, count);
  }
  if (include_test) {
    Device t;
    t.id = kTestDeviceId;
    t.name = "Gesher Test Camera";
    t.test = true;
    IMFMediaSource* source = nullptr;
    IMFSourceReader* reader = nullptr;
    HRESULT thr = NewTestReader(&source, &reader);
    if (SUCCEEDED(thr)) {
      // Its sizes as the source reader reads them from the media source.
      SetModes(&t, reader);
      SafeRelease(reader);
      source->Shutdown();
      SafeRelease(source);
      *status += "; test camera (GESHER_CAMERA_TEST) as a Media Foundation media source, " +
                 std::to_string(t.sizes.size()) + " YUY2 sizes";
    } else {
      t.sizes = {{640, 480}, {320, 240}};
      t.min_frame_durations_ns = {kTestFrameDurationNs, kTestFrameDurationNs};
      t.frame_durations_ns = {{kTestFrameDurationNs}, {kTestFrameDurationNs}};
      *status += "; test camera (GESHER_CAMERA_TEST) without Media Foundation (" + Hr(thr) +
                 "): frames made below it";
    }
    list.push_back(t);
  }
  return list;
}

// --- capture ---------------------------------------------------------------------------

// Waits for the next of 30 frames a second.
void Pace(ULONGLONG* next) {
  ULONGLONG now = GetTickCount64();
  if (*next != 0 && now < *next) Sleep(static_cast<DWORD>(*next - now));
  *next = std::max<ULONGLONG>(now, *next) + 33;
}

#ifdef GESHER_CAMERA_BROKER_HOST
class ReadCompletion final : public IMFSourceReaderCallback {
 public:
  ReadCompletion() : ready_(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}
  bool valid() const { return ready_ != nullptr; }

  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (out == nullptr) return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(IUnknown) && iid != __uuidof(IMFSourceReaderCallback)) return E_NOINTERFACE;
    *out = static_cast<IMFSourceReaderCallback*>(this);
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG refs = --refs_;
    if (refs == 0) delete this;
    return refs;
  }
  STDMETHODIMP OnReadSample(HRESULT result, DWORD, DWORD flags, LONGLONG,
                             IMFSample* sample) override {
    std::lock_guard lock(lock_);
    SafeRelease(sample_);
    sample_ = sample;
    if (sample_ != nullptr) sample_->AddRef();
    result_ = result;
    flags_ = flags;
    SetEvent(ready_);
    return S_OK;
  }
  STDMETHODIMP OnEvent(DWORD, IMFMediaEvent*) override { return S_OK; }
  STDMETHODIMP OnFlush(DWORD) override { return S_OK; }

  HRESULT Wait(ULONGLONG deadline, const std::function<bool()>& admitted,
               DWORD* flags, IMFSample** sample) {
    while (GetTickCount64() < deadline) {
      const DWORD wait = WaitForSingleObject(ready_, 50);
      if (wait == WAIT_OBJECT_0) {
        std::lock_guard lock(lock_);
        *flags = flags_;
        *sample = std::exchange(sample_, nullptr);
        return result_;
      }
      if (wait != WAIT_TIMEOUT) return HRESULT_FROM_WIN32(GetLastError());
      if (!admitted()) return E_ACCESSDENIED;
    }
    return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
  }

 private:
  ~ReadCompletion() {
    SafeRelease(sample_);
    if (ready_ != nullptr) CloseHandle(ready_);
  }
  std::atomic<ULONG> refs_{1};
  HANDLE ready_;
  std::mutex lock_;
  IMFSample* sample_ = nullptr;
  HRESULT result_ = E_UNEXPECTED;
  DWORD flags_ = 0;
};
#endif

class MfCapture : public Capture {
 public:
  ~MfCapture() override {
    read_trace_.Log();
    RestoreFocus();
    SafeRelease(camera_control_);
    SafeRelease(reader_);
    if (source_ != nullptr) source_->Shutdown();
    SafeRelease(source_);
#ifdef GESHER_CAMERA_BROKER_HOST
    SafeRelease(completion_);
#endif
  }

  HRESULT Init(IMFActivate* device, int w, int h) {
    HRESULT hr = NewReader(device, &source_, &reader_);
    if (FAILED(hr)) return hr;
    InitFocus();
    return Configure(w, h);
  }

  void InitFocus() {
    camera_control_ = CameraControlOf(source_);
    if (camera_control_ != nullptr) {
      // The focus as the device had it: restored on close, so Gesher's AF does not leave
      // the webcam in manual focus for other programs (UVC keeps control values).
      EnsureCom();
      initial_focus_saved_ = SUCCEEDED(camera_control_->Get(
          kCameraControlFocus, &initial_focus_, &initial_focus_flags_));
    }
  }

  void RestoreFocus() {
    if (camera_control_ == nullptr || !initial_focus_saved_ || !focus_changed_) return;
    EnsureCom();
    std::lock_guard<std::mutex> lock(focus_mutex_);
    camera_control_->Set(kCameraControlFocus, initial_focus_,
                         (initial_focus_flags_ & kCameraControlAuto) != 0 ? kCameraControlAuto
                                                                          : kCameraControlManual);
  }

  HRESULT Focus(int op, long* value, long* flags) override {
    *value = 0;
    *flags = 0;
    if (camera_control_ == nullptr) return E_NOTIMPL;
    EnsureCom();
    std::lock_guard<std::mutex> lock(focus_mutex_);
    LONG position = 0, current = 0;
    HRESULT hr = camera_control_->Get(kCameraControlFocus, &position, &current);
    if (op != kFocusGet) focus_changed_ = true;
    if (op == kFocusAuto) {
      if (FAILED(hr)) {
        // No current position to pass along: the driver's default.
        LONG min = 0, max = 0, step = 0, caps = 0;
        hr = camera_control_->GetRange(kCameraControlFocus, &min, &max, &step, &position, &caps);
      }
      if (SUCCEEDED(hr)) hr = camera_control_->Set(kCameraControlFocus, position, kCameraControlAuto);
    } else if (op == kFocusLock) {
      // Automatic focus off at the position it reached: the lens stays.
      if (SUCCEEDED(hr)) {
        hr = camera_control_->Set(kCameraControlFocus, position, kCameraControlManual);
      }
    } else if (op != kFocusGet) {
      return E_INVALIDARG;
    }
    if (FAILED(hr)) return hr;
    if (op != kFocusGet) hr = camera_control_->Get(kCameraControlFocus, &position, &current);
    if (SUCCEEDED(hr)) {
      *value = position;
      *flags = current;
    }
    return hr;
  }
#ifdef GESHER_CAMERA_BROKER_HOST
  HRESULT InitRevocable(IMFActivate* device, int w, int h, std::function<bool()> admitted) {
    completion_ = new ReadCompletion;
    if (!completion_->valid()) return HRESULT_FROM_WIN32(GetLastError());
    admitted_ = std::move(admitted);
    HRESULT hr = NewReader(device, &source_, &reader_, completion_);
    if (FAILED(hr)) return hr;
    if (!admitted_()) return E_ACCESSDENIED;
    InitFocus();
    return Configure(w, h);
  }
#endif

  // The test camera's media source (TestSource).
  HRESULT InitTest(int w, int h) {
    HRESULT hr = NewTestReader(&source_, &reader_);
    if (FAILED(hr)) return hr;
    paced_ = true;
    return Configure(w, h);
  }

 private:
  HRESULT Configure(int w, int h) {
    // The native size nearest to what was asked, at the fastest rate the device offers
    // at that size (what Camera2's minimum frame durations report); NV12 out.
    std::vector<Mode> modes = NativeModes(NativeTypes(reader_));
    if (modes.empty()) return static_cast<HRESULT>(0xC00D36B4);  // MF_E_INVALIDMEDIATYPE
    Mode best = modes[0];
    int64_t bestDiff = -1;
    for (const Mode& m : modes) {
      int64_t diff = static_cast<int64_t>(m.width) * m.height - static_cast<int64_t>(w) * h;
      if (diff < 0) diff = -diff;
      if (bestDiff < 0 || diff < bestDiff) {
        bestDiff = diff;
        best = m;
      }
    }
    // Select that native type on the source first, so the reader converts from it
    // rather than from another type of the same size at a slower rate.
    bool selected = false;
    IMFMediaType* native = nullptr;
    if (SUCCEEDED(reader_->GetNativeMediaType(kFirstVideoStream, best.type_index, &native))) {
      selected = SUCCEEDED(reader_->SetCurrentMediaType(kFirstVideoStream, nullptr, native));
      SafeRelease(native);
    }
    // With the native type selected, NV12 out at its size and rate; otherwise (or if
    // the reader refuses the rate) at its size, from whatever type the reader chooses.
    HRESULT hr = selected ? SetOutput(best, true) : E_FAIL;
    if (FAILED(hr)) hr = SetOutput(best, false);
    if (FAILED(hr)) return hr;
    width = best.width;
    height = best.height;
    type_index_ = selected ? static_cast<int64_t>(best.type_index) : -1;
    // The rate frames really come at: the source's current native type's (the output
    // type's only where the source does not say).
    frame_duration_ns = SourceFrameDurationNs();
    if (frame_duration_ns == 0) frame_duration_ns = TypeFrameDurationNs(nullptr);
    return S_OK;
  }

 public:
  HRESULT SetRate(int max_fps, bool* reachable) override {
    *reachable = true;
    Mode chosen;
    if (!ChooseRate(NativeTypes(reader_), width, height, max_fps, &chosen, reachable)) {
      return E_NOTIMPL;
    }
    if (static_cast<int64_t>(chosen.type_index) == type_index_) return S_OK;
    // Between reads on the capture thread: no frame is in flight.
    IMFMediaType* native = nullptr;
    HRESULT hr = reader_->GetNativeMediaType(kFirstVideoStream, chosen.type_index, &native);
    if (SUCCEEDED(hr)) hr = reader_->SetCurrentMediaType(kFirstVideoStream, nullptr, native);
    SafeRelease(native);
    if (FAILED(hr)) return hr;  // the source keeps its type; the output is unchanged
    hr = SetOutput(chosen, true);
    if (FAILED(hr)) hr = SetOutput(chosen, false);
    if (FAILED(hr)) {
      // The source took the new type but the reader no longer gives NV12 out: go back to
      // the previous type and output, so reading continues at the previous rate.
      Restore();
      return hr;
    }
    type_index_ = chosen.type_index;
    frame_duration_ns = SourceFrameDurationNs();
    if (frame_duration_ns == 0) frame_duration_ns = TypeFrameDurationNs(nullptr);
    return S_OK;
  }

 private:
  // Restores the native type `type_index_` (or, when the reader chose one, leaves the
  // source as the reader set it) and NV12 output at the open size; frame_duration_ns
  // follows what the source then runs at.
  void Restore() {
    Mode previous;
    previous.width = width;
    previous.height = height;
    bool selected = false;
    if (type_index_ >= 0) {
      for (const Mode& t : NativeTypes(reader_)) {
        if (static_cast<int64_t>(t.type_index) == type_index_) previous = t;
      }
      IMFMediaType* native = nullptr;
      if (SUCCEEDED(reader_->GetNativeMediaType(kFirstVideoStream,
                                                static_cast<DWORD>(type_index_), &native))) {
        selected = SUCCEEDED(reader_->SetCurrentMediaType(kFirstVideoStream, nullptr, native));
        SafeRelease(native);
      }
      if (!selected) type_index_ = -1;
    }
    if (FAILED(selected ? SetOutput(previous, true) : E_FAIL)) SetOutput(previous, false);
    frame_duration_ns = SourceFrameDurationNs();
    if (frame_duration_ns == 0) frame_duration_ns = TypeFrameDurationNs(nullptr);
  }

  // The frame duration of `type`'s rate (the reader's current output type when null).
  int64_t TypeFrameDurationNs(IMFMediaType* type) {
    IMFMediaType* current = type;
    if (current == nullptr &&
        FAILED(reader_->GetCurrentMediaType(kFirstVideoStream, &current))) {
      return 0;
    }
    int64_t duration = 0;
    UINT64 rate = 0;
    if (SUCCEEDED(current->GetUINT64(kMtFrameRate, &rate))) {
      Mode m;
      m.rate_num = static_cast<UINT32>(rate >> 32);
      m.rate_den = static_cast<UINT32>(rate & 0xFFFFFFFF);
      duration = FrameDurationNs(m);
    }
    if (type == nullptr) SafeRelease(current);
    return duration;
  }

  // The frame duration of the media source's current native type, 0 when unknown.
  int64_t SourceFrameDurationNs() {
    if (source_ == nullptr) return 0;
    int64_t duration = 0;
    IMFPresentationDescriptor* pd = nullptr;
    if (FAILED(source_->CreatePresentationDescriptor(&pd))) return 0;
    DWORD count = 0;
    pd->GetStreamDescriptorCount(&count);
    for (DWORD i = 0; i < count && duration == 0; ++i) {
      BOOL on = FALSE;
      IMFStreamDescriptor* sd = nullptr;
      if (FAILED(pd->GetStreamDescriptorByIndex(i, &on, &sd))) continue;
      IMFMediaTypeHandler* handler = nullptr;
      if (SUCCEEDED(sd->GetMediaTypeHandler(&handler))) {
        GUID major{};
        IMFMediaType* type = nullptr;
        if (SUCCEEDED(handler->GetMajorType(&major)) && major == kMediaTypeVideo &&
            SUCCEEDED(handler->GetCurrentMediaType(&type))) {
          duration = TypeFrameDurationNs(type);
          SafeRelease(type);
        }
        SafeRelease(handler);
      }
      SafeRelease(sd);
    }
    SafeRelease(pd);
    return duration;
  }

  // NV12 output of `mode`'s size (and its rate, if `with_rate` and stated).
  HRESULT SetOutput(const Mode& mode, bool with_rate) {
    IMFMediaType* type = nullptr;
    HRESULT hr = GetApi().MFCreateMediaType(&type);
    if (SUCCEEDED(hr)) hr = type->SetGUID(kMtMajorType, kMediaTypeVideo);
    if (SUCCEEDED(hr)) hr = type->SetGUID(kMtSubtype, kVideoFormatNv12);
    if (SUCCEEDED(hr)) {
      hr = type->SetUINT64(kMtFrameSize, (static_cast<UINT64>(mode.width) << 32) | mode.height);
    }
    if (SUCCEEDED(hr) && with_rate && mode.rate_num != 0) {
      hr = type->SetUINT64(kMtFrameRate,
                           (static_cast<UINT64>(mode.rate_num) << 32) | mode.rate_den);
    }
    if (SUCCEEDED(hr)) hr = reader_->SetCurrentMediaType(kFirstVideoStream, nullptr, type);
    SafeRelease(type);
    return hr;
  }

 public:
  HRESULT Read(uint8_t* nv12) override {
    TraceSample trace(read_trace_);
    if (paced_) Pace(&next_);
    trace.Step(0);
#ifdef GESHER_CAMERA_BROKER_HOST
    const ULONGLONG deadline = GetTickCount64() + 3000;
#endif
    for (;;) {
      DWORD stream = 0, flags = 0;
      LONGLONG timestamp = 0;
      IMFSample* sample = nullptr;
      HRESULT hr;
#ifdef GESHER_CAMERA_BROKER_HOST
      if (completion_) {
        if (!admitted_()) return E_ACCESSDENIED;
        hr = reader_->ReadSample(kFirstVideoStream, 0, nullptr, nullptr, nullptr, nullptr);
        if (SUCCEEDED(hr)) hr = completion_->Wait(deadline, admitted_, &flags, &sample);
      } else
#endif
      {
        hr = reader_->ReadSample(kFirstVideoStream, 0, &stream, &flags, &timestamp, &sample);
      }
      trace.Step(1);
      if (FAILED(hr)) {
        SafeRelease(sample);
        return hr;
      }
      if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
        SafeRelease(sample);
        return static_cast<HRESULT>(0xC00D36B4);  // MF_E_INVALIDMEDIATYPE
      }
      if (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM)) {
        SafeRelease(sample);
        return static_cast<HRESULT>(0xC00D3E84);  // MF_E_END_OF_STREAM
      }
      if (sample == nullptr) continue;  // a stream tick, no frame
      IMFMediaBuffer* buffer = nullptr;
      hr = sample->ConvertToContiguousBuffer(&buffer);
      SafeRelease(sample);
      trace.Step(2);
      if (FAILED(hr)) return hr;
      hr = CopyFrame(buffer, nv12);
      SafeRelease(buffer);
      trace.Step(3);
      return hr;
    }
  }

 private:
  HRESULT CopyFrame(IMFMediaBuffer* buffer, uint8_t* nv12) {
    size_t rows = static_cast<size_t>(height) * 3 / 2;
    IMF2DBuffer* buffer2d = nullptr;
    if (SUCCEEDED(buffer->QueryInterface(__uuidof(IMF2DBuffer),
                                         reinterpret_cast<void**>(&buffer2d)))) {
      BYTE* scan0 = nullptr;
      LONG pitch = 0;
      HRESULT hr = buffer2d->Lock2D(&scan0, &pitch);
      if (SUCCEEDED(hr)) {
        for (size_t y = 0; y < rows; ++y) {
          memcpy(nv12 + y * width, scan0 + static_cast<ptrdiff_t>(y) * pitch, width);
        }
        buffer2d->Unlock2D();
      }
      buffer2d->Release();
      return hr;
    }
    BYTE* data = nullptr;
    DWORD max = 0, length = 0;
    HRESULT hr = buffer->Lock(&data, &max, &length);
    if (FAILED(hr)) return hr;
    size_t need = static_cast<size_t>(width) * rows;
    memcpy(nv12, data, std::min<size_t>(need, length));
    buffer->Unlock();
    return length >= need ? S_OK : E_UNEXPECTED;
  }

  IMFMediaSource* source_ = nullptr;
  IMFSourceReader* reader_ = nullptr;
  AmCameraControl* camera_control_ = nullptr;  // the device's (not the test camera's)
  bool initial_focus_saved_ = false;
  bool focus_changed_ = false;
  LONG initial_focus_ = 0;
  LONG initial_focus_flags_ = 0;
  std::mutex focus_mutex_;
#ifdef GESHER_CAMERA_BROKER_HOST
  ReadCompletion* completion_ = nullptr;
  std::function<bool()> admitted_;
#endif
  int64_t type_index_ = -1;  // the selected native type, -1 when the reader chose one
  bool paced_ = false;  // the test camera's source makes frames at once: 30 a second here
  ULONGLONG next_ = 0;
  TraceStats read_trace_{"MF read", {"pace", "ReadSample", "contiguous buffer", "copy frame"}};
};

// The test camera where Media Foundation is missing: the same picture, made
// here, 30 frames a second.
class TestCapture : public Capture {
 public:
  HRESULT Read(uint8_t* nv12) override {
    Pace(&next_);
    TestPictureNv12(nv12, width, height, frame_++);
    return S_OK;
  }

 private:
  ULONGLONG next_ = 0;
  int frame_ = 0;
};

}  // namespace

const char* DescribeCaptureBackend(CaptureBackend backend) {
  switch (backend) {
    case CaptureBackend::kMfDevice:
      return "Media Foundation (IMFSourceReader over the device)";
    case CaptureBackend::kMfTestSource:
      return "Media Foundation (IMFSourceReader over the test media source, YUY2 to NV12)";
    case CaptureBackend::kSoftwareTestSource:
      return "frames made without Media Foundation";
    case CaptureBackend::kUnreported:
      return "a camera broker that did not report its capture backend";
  }
  return "an unknown capture backend";
}

const std::vector<Device>& List(std::string* status) {
  static std::string found;
  static const std::vector<Device>* list = new std::vector<Device>(FindDevices(&found, TestCameraWanted()));
  if (status != nullptr) *status = found;
  return *list;
}

namespace {

std::unique_ptr<Capture> OpenWithPolicy(const std::string& id, int width, int height,
                                       HRESULT* hr, const std::function<bool()>& admitted,
                                       bool include_test) {
  if (id == kTestDeviceId && include_test) {
    if (admitted && !admitted()) {
      *hr = E_ACCESSDENIED;
      return nullptr;
    }
    if (GetApi().missing.empty()) {
      // Through Media Foundation: its source reader over TestSource.
      auto capture = std::make_unique<MfCapture>();
      *hr = capture->InitTest(width, height);
      if (FAILED(*hr)) return nullptr;
      capture->backend = CaptureBackend::kMfTestSource;
      return capture;
    }
    auto capture = std::make_unique<TestCapture>();
    // The test camera's sizes: 640x480 and 320x240.
    bool small = width * height <= 320 * 240;
    capture->width = small ? 320 : 640;
    capture->height = small ? 240 : 480;
    capture->backend = CaptureBackend::kSoftwareTestSource;
    capture->frame_duration_ns = kTestFrameDurationNs;
    *hr = S_OK;
    return capture;
  }
  IMFActivate** devices = nullptr;
  UINT32 count = 0;
  *hr = EnumDevices(&devices, &count);
  if (FAILED(*hr)) return nullptr;
  std::unique_ptr<Capture> result;
  *hr = HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
  for (UINT32 i = 0; i < count && result == nullptr; ++i) {
    WCHAR* value = nullptr;
    UINT32 length = 0;
    if (FAILED(devices[i]->GetAllocatedString(kDevSourceSymbolicLink, &value, &length))) continue;
    bool match = Utf8(value) == id;
    CoTaskMemFree(value);
    if (!match) continue;
    auto capture = std::make_unique<MfCapture>();
#ifdef GESHER_CAMERA_BROKER_HOST
    *hr = admitted ? (admitted() ? capture->InitRevocable(devices[i], width, height, admitted)
                                 : E_ACCESSDENIED)
                   : capture->Init(devices[i], width, height);
#else
    *hr = capture->Init(devices[i], width, height);
#endif
    if (SUCCEEDED(*hr)) {
      capture->backend = CaptureBackend::kMfDevice;
      result = std::move(capture);
    }
  }
  FreeDevices(devices, count);
  return result;
}

}  // namespace

std::unique_ptr<Capture> Open(const std::string& id, int width, int height, HRESULT* hr) {
  return OpenWithPolicy(id, width, height, hr, {}, TestCameraWanted());
}

#ifdef GESHER_CAMERA_BROKER_HOST
bool BrokerTestCameraEnabled() {
  static const bool enabled = [] {
    const char* fixture = getenv("GESHER_CAMERA_TEST");
    return fixture != nullptr && strcmp(fixture, "1") == 0;
  }();
  return enabled;
}

std::vector<Device> EnumerateBrokerDevices(std::string* status) {
  // A transient reader failure would otherwise poison the guest's immutable
  // camera list for the entire process. Release the activation objects first.
  const auto start = GetTickCount64();
  bool retry = false;
  auto devices = FindDevices(status, BrokerTestCameraEnabled(), &retry);
  if (!devices.empty() || !retry || GetTickCount64() - start >= 1500) return devices;
  const auto first = *status;
  Sleep(150);
  devices = FindDevices(status, BrokerTestCameraEnabled());
  if (first.size() + status->size() < 8000) *status = first + "; retry: " + *status;
  return devices;
}

std::unique_ptr<Capture> OpenRevocable(const std::string& id, int width, int height, HRESULT* hr,
                                       std::function<bool()> admitted) {
  return OpenWithPolicy(id, width, height, hr, admitted, BrokerTestCameraEnabled());
}
#endif

}  // namespace gesher::devices::camera
