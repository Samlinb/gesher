// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Controlled COM sensor. The production helper's conversion, freshness,
// authorization, event lifetime and cancellation logic run unchanged.
#pragma once
#include <cstdlib>
#include "../../compat/binder/desktop_location.h"

namespace location_fixture {
struct Sensor final : ILocation, ILatLongReport {
  ULONG refs = 1;
  bool registered = false, revoke = false, stale = false, high = false;
  unsigned reads = 0;
  LOCATION_REPORT_STATUS state = REPORT_RUNNING;
  HRESULT next = S_OK;
  double latitude = 12.123456789;
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    if (id != __uuidof(ILatLongReport)) return E_NOINTERFACE;
    *out = static_cast<ILatLongReport*>(this);
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override { return --refs; }
  HRESULT STDMETHODCALLTYPE RegisterForReport(ILocationEvents*, REFIID type, DWORD) override {
    if (registered || type != __uuidof(ILatLongReport)) return E_FAIL;
    registered = true;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE UnregisterForReport(REFIID) override {
    registered = false;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetReport(REFIID, ILocationReport** value) override {
    ++reads;
    if (FAILED(next)) return next;
    if (revoke) state = REPORT_ACCESS_DENIED;
    *value = static_cast<ILatLongReport*>(this);
    AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetReportStatus(REFIID, LOCATION_REPORT_STATUS* out) override {
    *out = state;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetReportInterval(REFIID, DWORD*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetReportInterval(REFIID, DWORD) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetDesiredAccuracy(REFIID, LOCATION_DESIRED_ACCURACY*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE SetDesiredAccuracy(REFIID, LOCATION_DESIRED_ACCURACY accuracy) override {
    high = accuracy == LOCATION_DESIRED_ACCURACY_HIGH;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE RequestPermissions(HWND, IID*, ULONG, BOOL) override { std::abort(); }
  HRESULT STDMETHODCALLTYPE GetSensorID(SENSOR_ID*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetTimestamp(SYSTEMTIME* out) override {
    GetSystemTime(out);
    if (stale) out->wYear = 2000;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetValue(REFPROPERTYKEY key, PROPVARIANT* value) override {
    if (key.pid != SENSOR_DATA_TYPE_TRUE_HEADING_DEGREES.pid && key.pid != SENSOR_DATA_TYPE_SPEED_KNOTS.pid)
      return E_NOTIMPL;
    value->vt = VT_R8;
    value->dblVal = key.pid == SENSOR_DATA_TYPE_SPEED_KNOTS.pid ? 10 : 42;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetLatitude(double* out) override {
    *out = latitude;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetLongitude(double* out) override {
    *out = -45.6789;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetErrorRadius(double* out) override {
    *out = 200;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetAltitude(double*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetAltitudeError(double*) override { return E_NOTIMPL; }
};

inline void Check(void (*need)(bool, const char*)) {
  namespace loc = gesher::desktop_location;
  Sensor source;
  loc::Values reply;
  auto fix = [&](bool live) {
    reply.clear();
    auto hr = loc::Fix(&source, true, 60000, 50, [live] { return live; }, &reply);
    need(!source.registered && source.refs == 1, "location-cleanup");
    return hr;
  };
  source.state = REPORT_ACCESS_DENIED;
  need(fix(true) == E_ACCESSDENIED && source.reads == 0, "denied-before-read");
  source.state = REPORT_RUNNING;
  need(fix(false) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && source.reads == 0, "caller-gone");
  need(fix(true) == S_OK && source.high && reply.size() == 9 && reply[1] == L"12.123456789" &&
           reply[2] == L"-45.6789" && reply[3] == L"200" && reply[4] == L"NaN" && reply[5] == L"NaN" &&
           reply[6] == L"42" && std::abs(_wtof(reply[7].c_str()) - 5.1444444) < 1E-6,
       "report-precision-and-speed");
  source.revoke = true;
  need(fix(true) == E_ACCESSDENIED && reply.empty(), "revocation-before-return");
  source.revoke = false;
  source.state = REPORT_RUNNING;
  source.next = E_ACCESSDENIED;
  need(fix(true) == E_ACCESSDENIED, "provider-denied-getreport");
  source.next = S_OK;
  source.latitude = 91;
  need(fix(true) == E_INVALIDARG, "out-of-bounds");
  source.stale = true;
  need(fix(true) == HRESULT_FROM_WIN32(ERROR_TIMEOUT), "stale-fix-times-out");
}
}  // namespace location_fixture
