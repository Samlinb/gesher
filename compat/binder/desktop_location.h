// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once

// Called by the desktop helper on its COM STA. Only the authenticated private
// SystemServer can ask the broker to perform these operations. No prompt or
// coordinate read during the background check of Windows' location setting.
#include <windows.h>
#include <locationapi.h>
// Supply the two Win32 sensor property keys even when the SDK's
// import libraries have no definitions for them.
#include <initguid.h>
#include <sensors.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <iterator>
#include <string>
#include <vector>

namespace gesher::desktop_location {
using Microsoft::WRL::ComPtr;
using Values = std::vector<std::wstring>;

inline bool Milliseconds(const std::wstring& text, DWORD maximum, DWORD* result) {
  if (text.empty() || text.size() > 10) return false;
  uint64_t value = 0;
  for (auto c : text) {
    if (c < L'0' || c > L'9') return false;
    value = value * 10 + c - L'0';
  }
  if (value > maximum) return false;
  *result = static_cast<DWORD>(value);
  return true;
}

// The callback wakes the STA. Fetch the actual report and re-check
// access there to keep the report inside one COM apartment.
class Wake final : public ILocationEvents {
 public:
  HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (id != __uuidof(IUnknown) && id != __uuidof(ILocationEvents)) return E_NOINTERFACE;
    *out = static_cast<ILocationEvents*>(this);
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG left = --refs_;
    if (!left) delete this;
    return left;
  }
  HRESULT STDMETHODCALLTYPE OnLocationChanged(REFIID, ILocationReport*) override {
    SetEvent(event);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnStatusChanged(REFIID, LOCATION_REPORT_STATUS) override {
    SetEvent(event);
    return S_OK;
  }

 private:
  ~Wake() {
    if (event) CloseHandle(event);
  }
  std::atomic<ULONG> refs_{1};
};

inline std::wstring Decimal(double value) {
  char text[64];
  const auto written = std::to_chars(std::begin(text), std::end(text), value);
  return {text, written.ptr};
}

inline HRESULT Read(ILocation* service, DWORD age, Values* values) {
  ComPtr<ILocationReport> report;
  HRESULT hr = service->GetReport(__uuidof(ILatLongReport), &report);
  if (FAILED(hr)) return hr;
  if (hr != S_OK || !report) return E_UNEXPECTED;
  ComPtr<ILatLongReport> point;
  hr = report.As(&point);
  if (FAILED(hr)) return hr;
  if (!point) return E_UNEXPECTED;
  SYSTEMTIME time{};
  FILETIME file{}, now{};
  if (FAILED(hr = report->GetTimestamp(&time))) return hr;
  if (!SystemTimeToFileTime(&time, &file)) return E_INVALIDARG;
  GetSystemTimeAsFileTime(&now);
  const auto millis = [](FILETIME t) {
    return ((static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime) / 10000;
  };
  constexpr uint64_t epoch = 11644473600000ULL;
  const uint64_t stamp = millis(file), current = millis(now);
  if (stamp <= epoch || stamp > current || current - stamp > age) return HRESULT_FROM_WIN32(ERROR_NO_DATA);
  double lat = NAN, lon = NAN, radius = NAN, altitude = NAN, error = NAN;
  if (FAILED(hr = point->GetLatitude(&lat)) || FAILED(hr = point->GetLongitude(&lon)) ||
      FAILED(hr = point->GetErrorRadius(&radius)))
    return hr;
  if (!std::isfinite(lat) || std::abs(lat) > 90 || !std::isfinite(lon) || std::abs(lon) > 180 ||
      !std::isfinite(radius) || radius < 0)
    return E_INVALIDARG;
  const bool height = point->GetAltitude(&altitude) == S_OK && std::isfinite(altitude);
  const bool vertical =
      height && point->GetAltitudeError(&error) == S_OK && std::isfinite(error) && error >= 0;
  // These optional sensor properties are expressed in degrees true and
  // knots. Android expects degrees true and metres per second.
  auto motion = [&](REFPROPERTYKEY key, double scale) -> std::wstring {
    PROPVARIANT value{};
    const HRESULT result = report->GetValue(key, &value);
    const double number = value.vt == VT_R8 ? value.dblVal : -1;
    PropVariantClear(&value);
    if (result != S_OK || !std::isfinite(number) || number < 0 ||
        (key == SENSOR_DATA_TYPE_TRUE_HEADING_DEGREES && number > 360))
      return L"NaN";
    return Decimal(number * scale);
  };
  *values = {L"0",
             Decimal(lat),
             Decimal(lon),
             Decimal(radius),
             height ? Decimal(altitude) : L"NaN",
             vertical ? Decimal(error) : L"NaN",
             motion(SENSOR_DATA_TYPE_TRUE_HEADING_DEGREES, 1),
             motion(SENSOR_DATA_TYPE_SPEED_KNOTS, 1852.0 / 3600.0),
             std::to_wstring(stamp - epoch)};
  return S_OK;
}

inline HRESULT Status(ILocation* service, LOCATION_REPORT_STATUS* state) {
  const HRESULT hr = service->GetReportStatus(__uuidof(ILatLongReport), state);
  if (FAILED(hr)) return hr;
  if (hr != S_OK) return E_UNEXPECTED;
  if (*state == REPORT_ACCESS_DENIED) return E_ACCESSDENIED;
  if (*state == REPORT_NOT_SUPPORTED) return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
  if (*state != REPORT_RUNNING && *state != REPORT_INITIALIZING) return E_FAIL;
  return S_OK;
}

template <class Live>
HRESULT Fix(ILocation* service, bool high, DWORD age, DWORD timeout, Live live, Values* values) {
  LOCATION_REPORT_STATUS state{};
  HRESULT hr = Status(service, &state);
  if (FAILED(hr)) return hr;
  if (!live()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
  const auto& type = __uuidof(ILatLongReport);
  hr = service->SetDesiredAccuracy(type,
                                   high ? LOCATION_DESIRED_ACCURACY_HIGH : LOCATION_DESIRED_ACCURACY_DEFAULT);
  if (FAILED(hr)) return hr;
  ComPtr<Wake> signal;
  signal.Attach(new Wake);
  if (!signal->event) return HRESULT_FROM_WIN32(GetLastError());
  hr = service->RegisterForReport(signal.Get(), type, 0);
  if (FAILED(hr)) return hr;
  struct Stop {
    ILocation* service;
    ~Stop() { service->UnregisterForReport(__uuidof(ILatLongReport)); }
  } stop{service};
  // Windows may report RUNNING before GetReport has any data. Wait for
  // updates, periodically checking the authenticated client's lifetime.
  const auto deadline = GetTickCount64() + timeout;
  while (live()) {
    if (FAILED(hr = Status(service, &state))) return hr;
    if (state == REPORT_RUNNING) {
      Values result;
      hr = Read(service, age, &result);
      if (hr == S_OK) {
        if (!live()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
        hr = Status(service, &state);
        if (FAILED(hr)) return hr;
        if (state != REPORT_RUNNING) return HRESULT_FROM_WIN32(ERROR_NO_DATA);
        values->swap(result);
        return S_OK;
      }
      if (hr != HRESULT_FROM_WIN32(ERROR_NO_DATA)) return hr;
    }
    const auto now = GetTickCount64();
    if (now >= deadline) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    DWORD index = 0;
    hr = CoWaitForMultipleHandles(0, static_cast<DWORD>(std::min<ULONGLONG>(deadline - now, 500)), 1,
                                  &signal->event, &index);
    if (FAILED(hr) && hr != RPC_S_CALLPENDING) return hr;
  }
  return HRESULT_FROM_WIN32(ERROR_CANCELLED);
}

template <class Live>
DWORD Query(bool fix, const Values& args, DWORD flags, Live live, Values* values) {
  DWORD age = 0, timeout = 0;
  if (fix ? (args.size() != 2 || flags > 1 || !Milliseconds(args[0], 86400000, &age) ||
             !Milliseconds(args[1], 30000, &timeout) || !timeout)
          : (!args.empty() || flags))
    return ERROR_INVALID_PARAMETER;
  ComPtr<ILocation> service;
  HRESULT hr = CoCreateInstance(__uuidof(Location), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&service));
  if (SUCCEEDED(hr)) {
    if (fix)
      hr = Fix(service.Get(), flags != 0, age, timeout, live, values);
    else {
      LOCATION_REPORT_STATUS state{};
      hr = Status(service.Get(), &state);
      if (SUCCEEDED(hr)) *values = {L"0", std::to_wstring(state)};
    }
  }
  if (FAILED(hr)) *values = {std::to_wstring(hr)};
  return ERROR_SUCCESS;
}
}  // namespace gesher::desktop_location
