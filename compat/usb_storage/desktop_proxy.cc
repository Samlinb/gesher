// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#include "desktop_proxy.h"
#include <winhttp.h>
#include <atomic>
#include <cstdlib>
#include <new>
#include <map>
#include <memory>
#include <mutex>

namespace gesher::usb_storage {
namespace {
struct Internet { HINTERNET value = nullptr; ~Internet() { if (value) WinHttpCloseHandle(value); } };
struct Async {
  std::atomic<DWORD> status{ERROR_IO_PENDING};
  HANDLE complete = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  HINTERNET resolver = nullptr;
  ~Async() { if (complete) CloseHandle(complete); }
};
std::mutex contexts_mutex;
std::map<DWORD_PTR, std::shared_ptr<Async>> contexts;
DWORD_PTR next_context = 1;
void CALLBACK Completed(HINTERNET handle, DWORD_PTR opaque, DWORD status, void* value, DWORD size) {
  std::shared_ptr<Async> state;
  {
    std::lock_guard lock(contexts_mutex);
    const auto found = contexts.find(opaque);
    if (found == contexts.end()) return;
    state = found->second;
    if (handle != state->resolver) return;
    if (status == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) { contexts.erase(found); return; }
  }
  DWORD result = ERROR_SUCCESS;
  if (status == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR) {
    result = value && size == sizeof(WINHTTP_ASYNC_RESULT) ?
        static_cast<WINHTTP_ASYNC_RESULT*>(value)->dwError : ERROR_INVALID_DATA;
  } else if (status != WINHTTP_CALLBACK_STATUS_GETPROXYFORURL_COMPLETE) return;
  state->status.store(result);
  SetEvent(state->complete);
}
struct Impersonation {
  bool active = true;
  void Leave() { if (active) { if (!RevertToSelf()) std::abort(); active = false; } }
  ~Impersonation() { Leave(); }
};
}
DWORD ResolveDesktopProxy(HANDLE desktop, HANDLE requester, HANDLE stop,
    HANDLE service_stop, const std::wstring& url, std::wstring* result) try {
  if (!desktop || !requester || !stop || !result || url.empty() || url.size() > 8192 ||
      url.find_first_of(L"\r\n\t") != url.npos || url.find(L'\0') != url.npos) return ERROR_INVALID_PARAMETER;
  URL_COMPONENTS parts{}; parts.dwStructSize = sizeof(parts);
  parts.dwSchemeLength = parts.dwHostNameLength = 1;
  if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &parts) ||
      (parts.nScheme != INTERNET_SCHEME_HTTP && parts.nScheme != INTERNET_SCHEME_HTTPS)) return ERROR_INVALID_PARAMETER;
  if (WaitForSingleObject(requester, 0) != WAIT_TIMEOUT || WaitForSingleObject(stop, 0) != WAIT_TIMEOUT)
    return ERROR_CANCELLED;
  if (!ImpersonateLoggedOnUser(desktop)) return GetLastError();
  Impersonation impersonation;
  WINHTTP_CURRENT_USER_IE_PROXY_CONFIG config{};
  const BOOL configured = WinHttpGetIEProxyConfigForCurrentUser(&config);
  DWORD status = configured ? ERROR_SUCCESS : GetLastError();
  struct FreeConfig { WINHTTP_CURRENT_USER_IE_PROXY_CONFIG& value; ~FreeConfig() {
    GlobalFree(value.lpszAutoConfigUrl); GlobalFree(value.lpszProxy); GlobalFree(value.lpszProxyBypass);
  } } free_config{config};
  if (!configured && status != ERROR_FILE_NOT_FOUND) return status;
  if (!config.fAutoDetect && (!config.lpszAutoConfigUrl || !*config.lpszAutoConfigUrl)) return ERROR_NOT_FOUND;
  Internet session{WinHttpOpen(L"Gesher Desktop Proxy", WINHTTP_ACCESS_TYPE_NO_PROXY,
      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC)};
  if (!session.value) return GetLastError();
  if (!WinHttpSetTimeouts(session.value, 10000, 10000, 10000, 10000)) return GetLastError();
  auto state = std::make_shared<Async>();
  if (!state->complete) return GetLastError();
  Internet resolver;
  status = WinHttpCreateProxyResolver(session.value, &resolver.value);
  if (status != ERROR_SUCCESS) return status;
  DWORD_PTR context = 0;
  state->resolver = resolver.value;
  {
    std::lock_guard lock(contexts_mutex);
    if (contexts.size() >= 128 || next_context == UINTPTR_MAX) return ERROR_NOT_ENOUGH_QUOTA;
    context = next_context++;
    contexts.emplace(context, state);
  }
  const auto forget = [&] { std::lock_guard lock(contexts_mutex); contexts.erase(context); };
  if (!WinHttpSetOption(resolver.value, WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof(context))) {
    const DWORD error = GetLastError(); forget(); return error;
  }
  if (WinHttpSetStatusCallback(resolver.value, Completed, WINHTTP_CALLBACK_FLAG_GETPROXYFORURL_COMPLETE |
      WINHTTP_CALLBACK_FLAG_REQUEST_ERROR | WINHTTP_CALLBACK_FLAG_HANDLES, 0) == WINHTTP_INVALID_STATUS_CALLBACK) {
    const DWORD error = GetLastError(); forget(); return error;
  }
  WINHTTP_AUTOPROXY_OPTIONS options{};
  if (config.lpszAutoConfigUrl && *config.lpszAutoConfigUrl) {
    options.dwFlags = WINHTTP_AUTOPROXY_CONFIG_URL; options.lpszAutoConfigUrl = config.lpszAutoConfigUrl;
  } else {
    options.dwFlags = WINHTTP_AUTOPROXY_AUTO_DETECT;
    options.dwAutoDetectFlags = WINHTTP_AUTO_DETECT_TYPE_DHCP | WINHTTP_AUTO_DETECT_TYPE_DNS_A;
  }
  options.fAutoLogonIfChallenged = TRUE;
  status = WinHttpGetProxyForUrlEx(resolver.value, url.c_str(), &options, context);
  impersonation.Leave();
  if (status != ERROR_IO_PENDING && status != ERROR_SUCCESS) return status;
  if (status == ERROR_IO_PENDING) {
    const HANDLE waits[] = {state->complete, requester, stop, service_stop};
    const DWORD waited = WaitForMultipleObjects(service_stop ? 4 : 3, waits, FALSE, 30000);
    if (waited != WAIT_OBJECT_0) return waited == WAIT_TIMEOUT ? ERROR_TIMEOUT :
        waited == WAIT_FAILED ? GetLastError() : ERROR_CANCELLED;
    status = state->status.load();
    if (status != ERROR_SUCCESS) return status;
  }
  if (WaitForSingleObject(requester, 0) != WAIT_TIMEOUT || WaitForSingleObject(stop, 0) != WAIT_TIMEOUT ||
      (service_stop && WaitForSingleObject(service_stop, 0) != WAIT_TIMEOUT)) return ERROR_CANCELLED;
  WINHTTP_PROXY_RESULT proxy{};
  status = WinHttpGetProxyResult(resolver.value, &proxy);
  if (status != ERROR_SUCCESS) return status;
  struct FreeResult { WINHTTP_PROXY_RESULT& value; ~FreeResult() { WinHttpFreeProxyResult(&value); } } free_result{proxy};
  if (proxy.cEntries > 128) return ERROR_BUFFER_OVERFLOW;
  result->clear();
  for (DWORD index = 0; index < proxy.cEntries; ++index) {
    const auto& entry = proxy.pEntries[index];
    std::wstring one;
    if (!entry.fProxy || entry.fBypass) one = L"DIRECT";
    else {
      if (!entry.pwszProxy || !entry.ProxyPort || entry.ProxyScheme == INTERNET_SCHEME_SOCKS) return ERROR_NOT_SUPPORTED;
      std::wstring host(entry.pwszProxy);
      if (host.empty() || host.size() > 1024 || host.find_first_of(L"@\r\n\t /;\\") != host.npos) return ERROR_INVALID_DATA;
      if (host.find(L':') != host.npos && host.front() != L'[') host = L"[" + host + L"]";
      one = L"PROXY " + host + L":" + std::to_wstring(entry.ProxyPort);
    }
    if (!result->empty()) *result += L"; ";
    *result += one;
  }
  if (result->empty()) *result = L"DIRECT";
  return ERROR_SUCCESS;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
}
