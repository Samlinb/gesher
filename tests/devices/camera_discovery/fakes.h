// Copyright (C) 2026 The Gesher Authors. All Rights Reserved. See LICENSE.
// Isolated discovery fixture. Real Media Foundation attributes/media types;
// only device enumeration, activation/readers and clock/wait are controlled.
// No ordinary application or physical camera reaches these stand-ins.
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <atomic>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

struct DevSpec {
  bool has_id = true;
  std::vector<HRESULT> activate{S_OK};
  std::vector<HRESULT> first_type{S_OK};
  std::vector<HRESULT> create_reader{S_OK};
  DWORD activate_sleep_ms = 0;
};
static std::vector<DevSpec> g_specs;
static int g_round = -1;
static ULONGLONG g_clock = 0;
static int g_sleeps = 0;
static HRESULT g_enum_status = S_OK;
static std::atomic<int> g_live_activates{0};
static int g_live_at_enum = -1;
static std::atomic<int> g_activate_calls{0};
static std::atomic<int> g_shutdown_object_calls{0};
static std::atomic<int> g_live_sources{0};
static int g_created_sources = 0, g_shutdown_sources = 0;
static std::atomic<int> g_live_readers{0};

static HRESULT WINAPI RealCreateAttributes(IMFAttributes** a, UINT32 n);
static HRESULT WINAPI RealCreateMediaType(IMFMediaType** t);

struct FakeSource : IMFMediaSource {
  LONG refs = 1; size_t dev; int round;
  FakeSource(size_t d, int r) : dev(d), round(r) { ++g_live_sources; ++g_created_sources; }
  virtual ~FakeSource() {}
  STDMETHODIMP QueryInterface(REFIID iid, void** p) override {
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFMediaSource) || iid == __uuidof(IMFMediaEventGenerator)) { *p = this; AddRef(); return S_OK; }
    *p = nullptr; return E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs)); }
  STDMETHODIMP_(ULONG) Release() override { LONG r = InterlockedDecrement(&refs); if (!r) { --g_live_sources; delete this; } return static_cast<ULONG>(r); }
  STDMETHODIMP GetEvent(DWORD, IMFMediaEvent**) override { return E_NOTIMPL; }
  STDMETHODIMP BeginGetEvent(IMFAsyncCallback*, IUnknown*) override { return E_NOTIMPL; }
  STDMETHODIMP EndGetEvent(IMFAsyncResult*, IMFMediaEvent**) override { return E_NOTIMPL; }
  STDMETHODIMP QueueEvent(MediaEventType, REFGUID, HRESULT, const PROPVARIANT*) override { return E_NOTIMPL; }
  STDMETHODIMP GetCharacteristics(DWORD* c) override { *c = MFMEDIASOURCE_IS_LIVE; return S_OK; }
  STDMETHODIMP CreatePresentationDescriptor(IMFPresentationDescriptor**) override { return E_NOTIMPL; }
  STDMETHODIMP Start(IMFPresentationDescriptor*, const GUID*, const PROPVARIANT*) override { return E_NOTIMPL; }
  STDMETHODIMP Stop() override { return E_NOTIMPL; }
  STDMETHODIMP Pause() override { return E_NOTIMPL; }
  STDMETHODIMP Shutdown() override { ++g_shutdown_sources; return S_OK; }
};

struct FakeReader : IMFSourceReader {
  LONG refs = 1; HRESULT first;
  explicit FakeReader(HRESULT f) : first(f) { ++g_live_readers; }
  virtual ~FakeReader() {}
  STDMETHODIMP QueryInterface(REFIID iid, void** p) override {
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFSourceReader)) { *p = this; AddRef(); return S_OK; }
    *p = nullptr; return E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs)); }
  STDMETHODIMP_(ULONG) Release() override { LONG r = InterlockedDecrement(&refs); if (!r) { --g_live_readers; delete this; } return static_cast<ULONG>(r); }
  STDMETHODIMP GetStreamSelection(DWORD, BOOL*) override { return E_NOTIMPL; }
  STDMETHODIMP SetStreamSelection(DWORD, BOOL) override { return E_NOTIMPL; }
  STDMETHODIMP GetNativeMediaType(DWORD, DWORD i, IMFMediaType** out) override {
    *out = nullptr;
    if (FAILED(first)) return first;
    if (i >= 2) return MF_E_NO_MORE_TYPES;
    IMFMediaType* t = nullptr;
    HRESULT hr = RealCreateMediaType(&t);
    if (FAILED(hr)) return hr;
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    t->SetUINT64(MF_MT_FRAME_SIZE, i == 0 ? ((UINT64)1280 << 32 | 720) : ((UINT64)640 << 32 | 480));
    t->SetUINT64(MF_MT_FRAME_RATE, (UINT64)30 << 32 | 1);
    *out = t;
    return S_OK;
  }
  STDMETHODIMP GetCurrentMediaType(DWORD, IMFMediaType**) override { return E_NOTIMPL; }
  STDMETHODIMP SetCurrentMediaType(DWORD, DWORD*, IMFMediaType*) override { return E_NOTIMPL; }
  STDMETHODIMP SetCurrentPosition(REFGUID, REFPROPVARIANT) override { return E_NOTIMPL; }
  STDMETHODIMP ReadSample(DWORD, DWORD, DWORD*, DWORD*, LONGLONG*, IMFSample**) override { return E_NOTIMPL; }
  STDMETHODIMP Flush(DWORD) override { return E_NOTIMPL; }
  STDMETHODIMP GetServiceForStream(DWORD, REFGUID, REFIID, LPVOID*) override { return E_NOTIMPL; }
  STDMETHODIMP GetPresentationAttribute(DWORD, REFGUID, PROPVARIANT*) override { return E_NOTIMPL; }
};

#define FWD(name, params, args) STDMETHODIMP name params override { return a->name args; }
struct FakeActivate : IMFActivate {
  LONG refs = 1; IMFAttributes* a = nullptr; size_t dev; int round;
  FakeActivate(size_t d, int r) : dev(d), round(r) {
    RealCreateAttributes(&a, 4);
    if (g_specs[d].has_id) {
      wchar_t id[64]; swprintf(id, 64, L"\\\\?\\fake#dev%u", (unsigned)d);
      a->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, id);
    }
    wchar_t name[64]; swprintf(name, 64, L"Fake Camera %u", (unsigned)d);
    a->SetString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, name);
    ++g_live_activates;
  }
  virtual ~FakeActivate() { a->Release(); --g_live_activates; }
  STDMETHODIMP QueryInterface(REFIID iid, void** p) override {
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFActivate) || iid == __uuidof(IMFAttributes)) { *p = this; AddRef(); return S_OK; }
    *p = nullptr; return E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs)); }
  STDMETHODIMP_(ULONG) Release() override { LONG r = InterlockedDecrement(&refs); if (!r) delete this; return static_cast<ULONG>(r); }
  FWD(GetItem, (REFGUID k, PROPVARIANT* v), (k, v))
  FWD(GetItemType, (REFGUID k, MF_ATTRIBUTE_TYPE* t), (k, t))
  FWD(CompareItem, (REFGUID k, REFPROPVARIANT v, BOOL* r), (k, v, r))
  FWD(Compare, (IMFAttributes* o, MF_ATTRIBUTES_MATCH_TYPE m, BOOL* r), (o, m, r))
  FWD(GetUINT32, (REFGUID k, UINT32* v), (k, v))
  FWD(GetUINT64, (REFGUID k, UINT64* v), (k, v))
  FWD(GetDouble, (REFGUID k, double* v), (k, v))
  FWD(GetGUID, (REFGUID k, GUID* v), (k, v))
  FWD(GetStringLength, (REFGUID k, UINT32* v), (k, v))
  FWD(GetString, (REFGUID k, LPWSTR v, UINT32 n, UINT32* l), (k, v, n, l))
  FWD(GetAllocatedString, (REFGUID k, LPWSTR* v, UINT32* l), (k, v, l))
  FWD(GetBlobSize, (REFGUID k, UINT32* v), (k, v))
  FWD(GetBlob, (REFGUID k, UINT8* b, UINT32 n, UINT32* l), (k, b, n, l))
  FWD(GetAllocatedBlob, (REFGUID k, UINT8** b, UINT32* l), (k, b, l))
  FWD(GetUnknown, (REFGUID k, REFIID i, LPVOID* p), (k, i, p))
  FWD(SetItem, (REFGUID k, REFPROPVARIANT v), (k, v))
  FWD(DeleteItem, (REFGUID k), (k))
  FWD(DeleteAllItems, (), ())
  FWD(SetUINT32, (REFGUID k, UINT32 v), (k, v))
  FWD(SetUINT64, (REFGUID k, UINT64 v), (k, v))
  FWD(SetDouble, (REFGUID k, double v), (k, v))
  FWD(SetGUID, (REFGUID k, REFGUID v), (k, v))
  FWD(SetString, (REFGUID k, LPCWSTR v), (k, v))
  FWD(SetBlob, (REFGUID k, const UINT8* b, UINT32 n), (k, b, n))
  FWD(SetUnknown, (REFGUID k, IUnknown* u), (k, u))
  FWD(LockStore, (), ())
  FWD(UnlockStore, (), ())
  FWD(GetCount, (UINT32* n), (n))
  FWD(GetItemByIndex, (UINT32 i, GUID* k, PROPVARIANT* v), (i, k, v))
  FWD(CopyAllItems, (IMFAttributes* d), (d))
  STDMETHODIMP ActivateObject(REFIID, void** p) override {
    ++g_activate_calls;
    *p = nullptr;
    const DevSpec& s = g_specs[dev];
    g_clock += s.activate_sleep_ms;
    HRESULT hr = s.activate[std::min<size_t>(static_cast<size_t>(round), s.activate.size() - 1)];
    if (FAILED(hr)) return hr;
    *p = static_cast<IMFMediaSource*>(new FakeSource(dev, round));
    return S_OK;
  }
  STDMETHODIMP ShutdownObject() override { ++g_shutdown_object_calls; return S_OK; }
  STDMETHODIMP DetachObject() override { return S_OK; }
};

static HRESULT WINAPI FakeEnum(IMFAttributes*, IMFActivate*** out, UINT32* count) {
  ++g_round;
  if (g_round == 1) g_live_at_enum = g_live_activates.load() + g_live_sources.load() + g_live_readers.load();
  *out = nullptr; *count = 0;
  if (FAILED(g_enum_status)) return g_enum_status;
  *count = static_cast<UINT32>(g_specs.size());
  *out = static_cast<IMFActivate**>(CoTaskMemAlloc(sizeof(IMFActivate*) * (g_specs.size() + 1)));
  for (size_t i = 0; i < g_specs.size(); ++i) (*out)[i] = new FakeActivate(i, g_round);
  return S_OK;
}

static HRESULT WINAPI FakeCreateReader(IMFMediaSource* source, IMFAttributes*, IMFSourceReader** reader) {
  auto* s = static_cast<FakeSource*>(source);
  const DevSpec& spec = g_specs[s->dev];
  *reader = nullptr;
  const HRESULT created = spec.create_reader[std::min<size_t>(static_cast<size_t>(s->round), spec.create_reader.size() - 1)];
  if (FAILED(created)) return created;
  HRESULT first = spec.first_type[std::min<size_t>(static_cast<size_t>(s->round), spec.first_type.size() - 1)];
  *reader = new FakeReader(first);
  return S_OK;
}

static FARPROC HarnessGetProcAddress(HMODULE m, const char* name) {
  if (!strcmp(name, "MFEnumDeviceSources")) return reinterpret_cast<FARPROC>(reinterpret_cast<void*>(&FakeEnum));
  if (!strcmp(name, "MFCreateSourceReaderFromMediaSource")) return reinterpret_cast<FARPROC>(reinterpret_cast<void*>(&FakeCreateReader));
  return GetProcAddress(m, name);
}
static FARPROC RealProc(const char* name) {
  return GetProcAddress(LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), name);
}
static HRESULT WINAPI RealCreateAttributes(IMFAttributes** a, UINT32 n) {
  static auto f = reinterpret_cast<HRESULT(WINAPI*)(IMFAttributes**, UINT32)>(reinterpret_cast<void*>(RealProc("MFCreateAttributes")));
  return f(a, n);
}
static HRESULT WINAPI RealCreateMediaType(IMFMediaType** t) {
  static auto f = reinterpret_cast<HRESULT(WINAPI*)(IMFMediaType**)>(reinterpret_cast<void*>(RealProc("MFCreateMediaType")));
  return f(t);
}
static ULONGLONG HarnessTickCount64() { return g_clock; }
static void HarnessSleep(DWORD ms) { g_clock += ms; ++g_sleeps; }
#define GetProcAddress HarnessGetProcAddress
#define GetTickCount64 HarnessTickCount64
#define Sleep HarnessSleep
