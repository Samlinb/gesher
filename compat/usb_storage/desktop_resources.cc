// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#include "desktop_resources.h"
#include "authority_launch.h"
#include "protected_owner_jobs.h"
#include "../net/desktop_resources_snapshot.h"
#include <aclapi.h>
#include <sddl.h>
#include <shlobj.h>
#include <wincrypt.h>
#include <winhttp.h>
#include <wtsapi32.h>
#include <array>
#include <algorithm>
#include <cstdlib>
#include <new>
#include <string_view>
#include <system_error>

namespace gesher::usb_storage {
namespace {
struct Handle { HANDLE value; ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); } };
struct Local { void* value; ~Local() { if (value) LocalFree(value); } };
struct Store { HCERTSTORE value; ~Store() { if (value) CertCloseStore(value, 0); } };
DWORD OpenFixed(const std::wstring& path, DWORD limit, Handle* source, DWORD* size) {
  if (path.size() < 4 || path[1] != L':' || path[2] != L'\\') return ERROR_INVALID_NAME;
  std::vector<HANDLE> parents;
  struct Close { std::vector<HANDLE>& handles; ~Close() { for (HANDLE handle : handles) CloseHandle(handle); } } close{parents};
  for (size_t end = 3;;) {
    const bool file = end == path.size();
    const auto current = path.substr(0, end);
    HANDLE pin = CreateFileW(current.c_str(), file ? GENERIC_READ : FILE_READ_ATTRIBUTES,
        file ? FILE_SHARE_READ : FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | (file ? 0 : FILE_FLAG_BACKUP_SEMANTICS), nullptr);
    if (pin == INVALID_HANDLE_VALUE) return GetLastError();
    Handle own{pin}; BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(pin, &info)) return GetLastError();
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == file ||
        (file && (info.nNumberOfLinks != 1 || info.nFileSizeHigh || info.nFileSizeLow > limit))) return ERROR_ACCESS_DENIED;
    if (file) {
      *size = info.nFileSizeLow;
      source->value = pin;
      own.value = nullptr;
      return ERROR_SUCCESS;
    }
    parents.push_back(pin); own.value = nullptr;
    end = path.find(L'\\', end + (end == 3 ? 0 : 1));
    if (end == path.npos) end = path.size();
  }
}
DWORD ReadFixed(const std::wstring& path, std::string* output) {
  Handle source{}; DWORD size = 0, read = 0;
  const DWORD status = OpenFixed(path, 65536, &source, &size);
  if (status != ERROR_SUCCESS) return status;
  output->resize(size);
  if (!ReadFile(source.value, output->data(), size, &read, nullptr)) return GetLastError();
  return read == size && output->find('\0') == output->npos ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}
std::string FixedProperties(const std::string& input, std::initializer_list<std::string_view> keys) {
  std::string output;
  const auto trim = [](std::string_view value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t' || value.front() == '\r')) value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\r')) value.remove_suffix(1);
    return value;
  };
  for (size_t at = 0; at < input.size();) {
    const auto end = input.find('\n', at);
    auto line = trim(std::string_view(input).substr(at, end == input.npos ? input.size() - at : end - at));
    at = end == input.npos ? input.size() : end + 1;
    const auto equal = line.find('=');
    if (equal == line.npos) continue;
    const auto key = trim(line.substr(0, equal)), value = trim(line.substr(equal + 1));
    if (std::find(keys.begin(), keys.end(), key) == keys.end()) continue;
    if (!std::all_of(value.begin(), value.end(), [](char c) { return
        (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == ',' || c == ':' || c == ' ' || c == '\t'; })) continue;
    output.append(key).append("=").append(value).append("\n");
  }
  return output;
}
std::wstring Sid(PSID sid) {
  wchar_t* value = nullptr;
  if (!ConvertSidToStringSidW(sid, &value)) return {};
  Local owner{value}; return value;
}
void Property(std::string* output, std::string_view key, std::wstring_view value) {
  output->append(key).push_back('=');
  constexpr char hex[] = "0123456789abcdef";
  for (wchar_t c : value) {
    if (c >= 32 && c < 127) {
      if (c == L'\\' || c == L'=' || c == L':' || c == L'#' || c == L'!') output->push_back('\\');
      output->push_back(static_cast<char>(c));
    } else {
      output->append("\\u");
      for (int shift = 12; shift >= 0; shift -= 4) output->push_back(hex[(static_cast<uint16_t>(c) >> shift) & 15]);
    }
  }
  output->push_back('\n');
}
std::wstring PublicProxyValue(std::wstring value) {
  // A PAC query may contain an email address. Redact only actual URL/proxy
  // authority credentials; the native resolver reads the unmodified WTS config.
  size_t at = 0;
  while (at < value.size()) {
    const auto end = value.find_first_of(L"; \t", at);
    const auto limit = end == value.npos ? value.size() : end;
    const auto scheme = value.find(L"://", at);
    const auto equal = value.find(L'=', at);
    const auto start = scheme != value.npos && scheme < limit ? scheme + 3 :
        equal != value.npos && equal < limit ? equal + 1 : at;
    const auto boundary = value.find_first_of(L"/?#", start);
    const auto authority_end = boundary == value.npos || boundary > limit ? limit : boundary;
    const auto userinfo = authority_end ? value.rfind(L'@', authority_end - 1) : value.npos;
    if (userinfo != value.npos && userinfo >= start && userinfo < authority_end) {
      value.erase(start, userinfo - start + 1); at = start; continue;
    }
    at = limit == value.size() ? value.size() : limit + 1;
  }
  return value;
}
DWORD Certificates(const std::wstring& sid, const wchar_t* name, std::string* output, std::string* microsoft = nullptr) {
  size_t certificates = 0;
  for (DWORD scope : {CERT_SYSTEM_STORE_LOCAL_MACHINE, CERT_SYSTEM_STORE_USERS}) {
    const auto location = scope == CERT_SYSTEM_STORE_USERS ? sid + L"\\" + name : std::wstring(name);
    Store store{CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0,
        scope | CERT_STORE_READONLY_FLAG | CERT_STORE_OPEN_EXISTING_FLAG, location.c_str())};
    if (!store.value) {
      const DWORD error = GetLastError();
      if (error == ERROR_FILE_NOT_FOUND || error == static_cast<DWORD>(CRYPT_E_NOT_FOUND)) continue;
      return error;
    }
    PCCERT_CONTEXT certificate = nullptr;
    while ((certificate = CertEnumCertificatesInStore(store.value, certificate)) != nullptr) {
      if (++certificates > 16384 || certificate->cbCertEncoded > 1024 * 1024 || output->size() > 32 * 1024 * 1024) {
        CertFreeCertificateContext(certificate); return ERROR_NOT_ENOUGH_QUOTA;
      }
      DWORD count = 0;
      if (!CryptBinaryToStringA(certificate->pbCertEncoded, certificate->cbCertEncoded,
          CRYPT_STRING_BASE64HEADER | CRYPT_STRING_NOCR, nullptr, &count)) {
        const DWORD error = GetLastError(); CertFreeCertificateContext(certificate); return error;
      }
      std::string pem(count, '\0');
      if (!CryptBinaryToStringA(certificate->pbCertEncoded, certificate->cbCertEncoded,
          CRYPT_STRING_BASE64HEADER | CRYPT_STRING_NOCR, pem.data(), &count)) {
        const DWORD error = GetLastError(); CertFreeCertificateContext(certificate); return error;
      }
      if (count && pem[count - 1] == '\0') --count;
      output->append(pem.data(), count);
      if (microsoft) {
        std::array<BYTE, 32> root_program{}; DWORD property_size = static_cast<DWORD>(root_program.size());
        if (CertGetCertificateContextProperty(certificate, CERT_AUTH_ROOT_SHA256_HASH_PROP_ID, root_program.data(), &property_size)) {
          std::array<BYTE, 20> hash{}; DWORD hash_size = static_cast<DWORD>(hash.size());
          if (property_size != root_program.size() || !CertGetCertificateContextProperty(certificate,
              CERT_SHA1_HASH_PROP_ID, hash.data(), &hash_size) || hash_size != hash.size()) {
            const DWORD error = GetLastError(); CertFreeCertificateContext(certificate); return error ? error : ERROR_INVALID_DATA;
          }
          constexpr char hex[] = "0123456789abcdef";
          for (BYTE byte : hash) { microsoft->push_back(hex[byte >> 4]); microsoft->push_back(hex[byte & 15]); }
          microsoft->push_back('\n');
        } else if (GetLastError() != static_cast<DWORD>(CRYPT_E_NOT_FOUND)) {
          const DWORD error = GetLastError(); CertFreeCertificateContext(certificate); return error;
        }
      }
    }
    if (GetLastError() != static_cast<DWORD>(CRYPT_E_NOT_FOUND) && GetLastError() != ERROR_NO_MORE_ITEMS) return GetLastError();
  }
  return ERROR_SUCCESS;
}
}
// Only the desktop token opens desktop inputs. The server receives private
// copies, never a path back to a desktop-owned APK or an additional grant.
bool DesktopResources::StageMicrog(const std::wstring& stage) const {
  constexpr const wchar_t* slots[] = {L"com.google.android.gms", L"com.android.vending", L"com.google.android.gsf"};
  struct Input { Handle file{}; DWORD size = 0; };
  Input inputs[std::size(slots)];
  for (const auto* slot : slots) {
    if (!DeleteFileW((stage + L"\\" + slot + L".apk").c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND)
      return false;
  }
  {
    if (!ImpersonateLoggedOnUser(token_)) return false;
    struct Revert { ~Revert() { if (!RevertToSelf()) std::abort(); } } revert;
    std::string marker;
    if (ReadFixed(desktop_profile_ + L"\\microg.enabled", &marker) != ERROR_SUCCESS ||
        (marker != "official-microg-v1\r\n" && marker != "official-microg-v1\n" && marker != "official-microg-v1"))
      return false;
    for (size_t i = 0; i < std::size(slots); ++i) {
      const auto path = desktop_profile_ + L"\\system\\priv-app\\" + slots[i] + L"\\base.apk";
      const auto status = OpenFixed(path, 256 * 1024 * 1024, &inputs[i].file, &inputs[i].size);
      if (i && (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND)) continue;
      if (status != ERROR_SUCCESS || !inputs[i].size) return false;
    }
  }
  std::array<char, 65536> buffer;
  for (size_t i = 0; i < std::size(slots); ++i) {
    if (!inputs[i].size) continue;
    Handle out{CreateFileW((stage + L"\\" + slots[i] + L".apk").c_str(), GENERIC_WRITE, 0,
        nullptr, CREATE_NEW, FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
    if (out.value == INVALID_HANDLE_VALUE) return false;
    while (inputs[i].size) {
      const auto count = std::min<DWORD>(inputs[i].size, static_cast<DWORD>(buffer.size()));
      DWORD read = 0, written = 0;
      if (!ReadFile(inputs[i].file.value, buffer.data(), count, &read, nullptr) || read != count ||
          !WriteFile(out.value, buffer.data(), count, &written, nullptr) || written != count) return false;
      inputs[i].size -= count;
    }
  }
  return true;
}

DesktopResources::~DesktopResources() {
  if (stop_) SetEvent(stop_);
  if (worker_.joinable()) worker_.join();
  if (token_) CloseHandle(token_);
  if (stop_) CloseHandle(stop_);
  for (HANDLE directory : directories_) CloseHandle(directory);
}
DWORD DesktopResources::Write(const std::wstring& name, const std::string& bytes) {
  const auto path = directory_ + L"\\" + name, temporary = path + L".native.tmp";
  Handle file{CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
  if (file.value == INVALID_HANDLE_VALUE) return GetLastError();
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(file.value, &info)) return GetLastError();
  if (info.nNumberOfLinks != 1 || (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) return ERROR_ACCESS_DENIED;
  DWORD written = 0;
  if (!WriteFile(file.value, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr)) return GetLastError();
  if (written != bytes.size()) return ERROR_WRITE_FAULT;
  if (!FlushFileBuffers(file.value)) return GetLastError();
  CloseHandle(file.value); file.value = nullptr;
  return MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) ? ERROR_SUCCESS : GetLastError();
}
DWORD DesktopResources::LocaleSnapshot(std::string* output, const char** startup_stage) {
  HANDLE job_raw = nullptr;
  DWORD status = CreateProtectedOwnerJob(&job_raw);
  if (status != ERROR_SUCCESS) return status;
  Handle job{job_raw};
  HANDLE reader_raw = nullptr, writer_raw = nullptr;
  if (!CreatePipe(&reader_raw, &writer_raw, nullptr, 65536)) return GetLastError();
  Handle reader{reader_raw}, writer{writer_raw};
  Handle empty{CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
      nullptr, OPEN_EXISTING, 0, nullptr)};
  if (empty.value == INVALID_HANDLE_VALUE) return GetLastError();
  DWORD session = 0, bytes = 0;
  if (!GetTokenInformation(token_, TokenSessionId, &session, sizeof(session), &bytes)) return GetLastError();
  PSID sid = nullptr;
  if (!ConvertStringSidToSidW(sid_.c_str(), &sid)) return GetLastError();
  Local own_sid{sid};
  wchar_t windows[MAX_PATH]{};
  if (!GetWindowsDirectoryW(windows, MAX_PATH)) return GetLastError();
  std::wstring environment = L"PATH=" + runtime_ + L";" + windows + L"\\System32";
  environment.push_back(L'\0'); environment += L"SystemRoot=" + std::wstring(windows);
  environment.push_back(L'\0'); environment.push_back(L'\0');
  const auto image = runtime_ + L"\\gesher-filesystem-host.exe";
  AuthorityLaunchSpec spec{image.c_str(), runtime_.c_str(), L"--desktop-locale", environment,
      {}, sid, session, nullptr, job.value};
  spec.standard_handles = {empty.value, writer.value, empty.value};
  std::unique_ptr<AuthorityLaunch> child;
  // Windows DLLs must reopen the helper's own new objects as its real desktop
  // user. This is the ordinary desktop helper boundary, not the private user;
  // process, initial thread and token-control descriptors stay SYSTEM-owned.
  status = AuthorityLaunch::CreateDesktop(token_, spec, &child, startup_stage, true);
  if (status == ERROR_SUCCESS) status = child->Resume();
  if (status != ERROR_SUCCESS) return status;
  const HANDLE waits[] = {stop_, child->process()};
  const DWORD wait = WaitForMultipleObjects(2, waits, FALSE, 15000);
  if (wait != WAIT_OBJECT_0 + 1) return wait == WAIT_TIMEOUT ? ERROR_TIMEOUT : ERROR_CANCELLED;
  DWORD code = 0;
  if (!GetExitCodeProcess(child->process(), &code)) return GetLastError();
  if (code) return code;
  DWORD available = 0;
  if (!PeekNamedPipe(reader.value, nullptr, 0, nullptr, &available, nullptr)) return GetLastError();
  if (!available || available > 60000) return ERROR_INVALID_DATA;
  output->resize(available); DWORD read = 0;
  if (!ReadFile(reader.value, output->data(), available, &read, nullptr) || read != available) return ERROR_READ_FAULT;
  std::map<std::string, std::wstring> values;
  if (!net::desktop_resources::Properties(*output, &values) || !values.contains("localeName") ||
      !values.contains("uiLanguages")) return ERROR_INVALID_DATA;
  return ERROR_SUCCESS;
}
DWORD DesktopResources::Refresh(const char** startup_stage) {
  const auto stage = [startup_stage](const char* name) { if (startup_stage) *startup_stage = name; };
  stage("data.desktop-resources.locale-snapshot");
  std::string locale;
  DWORD status = LocaleSnapshot(&locale, startup_stage);
  if (status != ERROR_SUCCESS) return status;
  const auto generation = std::to_string(++generation_);
  stage("data.desktop-resources.state-pending");
  status = Write(L"state.properties", "ready=false\ngeneration=" + generation + "\n");
  if (status != ERROR_SUCCESS) return status;
  stage("data.desktop-resources.locale-publication");
  status = Write(L"locale.properties", locale);
  if (status != ERROR_SUCCESS) return status;
  for (const auto* name : {L"ROOT", L"CA", L"AuthRoot", L"Disallowed"}) {
    stage("data.desktop-resources.certificates");
    std::string pem, microsoft;
    status = Certificates(sid_, name, &pem, std::wstring_view(name) == L"ROOT" ? &microsoft : nullptr);
    if (status == ERROR_SUCCESS) status = Write(std::wstring(name) + L".pem", pem);
    if (status == ERROR_SUCCESS && std::wstring_view(name) == L"ROOT") status = Write(L"MicrosoftRootSha1.txt", microsoft);
    if (status != ERROR_SUCCESS) return status;
  }
  stage("data.desktop-resources.proxy-impersonation");
  if (!ImpersonateLoggedOnUser(token_)) return GetLastError();
  WINHTTP_CURRENT_USER_IE_PROXY_CONFIG proxy{};
  stage("data.desktop-resources.proxy-query");
  const BOOL configured = WinHttpGetIEProxyConfigForCurrentUser(&proxy);
  const DWORD proxy_error = configured ? ERROR_SUCCESS : GetLastError();
  if (!RevertToSelf()) std::abort();
  struct FreeProxy { WINHTTP_CURRENT_USER_IE_PROXY_CONFIG& value; ~FreeProxy() {
    GlobalFree(value.lpszAutoConfigUrl); GlobalFree(value.lpszProxy); GlobalFree(value.lpszProxyBypass);
  } } release_proxy{proxy};
  if (!configured && proxy_error != ERROR_FILE_NOT_FOUND) return proxy_error;
  std::string properties;
  Property(&properties, "autoDetect", proxy.fAutoDetect ? L"true" : L"false");
  for (const auto& item : {std::pair{"autoConfigUrl", proxy.lpszAutoConfigUrl},
       std::pair{"proxy", proxy.lpszProxy}, std::pair{"bypass", proxy.lpszProxyBypass}}) {
    const std::wstring_view value(item.second ? item.second : L"");
    if (value.size() > 8192) return ERROR_INVALID_DATA;
    Property(&properties, item.first, std::string_view(item.first) == "bypass" ? std::wstring(value) : PublicProxyValue(std::wstring(value)));
  }
  stage("data.desktop-resources.proxy-publication");
  status = Write(L"proxy.properties", properties);
  if (status != ERROR_SUCCESS) return status;
  PWSTR profile = nullptr;
  stage("data.desktop-resources.user-profile");
  if (FAILED(SHGetKnownFolderPath(FOLDERID_Profile, KF_FLAG_DONT_VERIFY, token_, &profile))) return ERROR_PATH_NOT_FOUND;
  properties.clear(); Property(&properties, "userProfile", profile); CoTaskMemFree(profile);
  Property(&properties, "userSid", sid_);
  stage("data.desktop-resources.desktop-publication");
  status = Write(L"desktop.properties", properties);
  if (status != ERROR_SUCCESS) return status;
  for (const auto* file : {L"camera.properties", L"pc-storage.properties"}) {
    stage("data.desktop-resources.settings-snapshot");
    std::string source;
    status = ReadFixed(data_ + L"\\system\\" + file, &source);
    if (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) status = ERROR_SUCCESS;
    if (status != ERROR_SUCCESS) return status;
    status = Write(file, std::wstring_view(file) == L"camera.properties" ? FixedProperties(source, {"image_picker_fallback"}) :
        FixedProperties(source, {"pc_storage_enabled", "pc_drives", "portable_context"}));
    if (status != ERROR_SUCCESS) return status;
  }
  std::string camera;
  stage("data.desktop-resources.camera-snapshot");
  status = ReadFixed(data_.substr(0, data_.find_last_of(L'\\')) + L"\\camera-rear", &camera);
  if (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) {
    if (!ImpersonateLoggedOnUser(token_)) return GetLastError();
    struct Revert { ~Revert() { if (!RevertToSelf()) std::abort(); } } revert;
    status = ReadFixed(desktop_profile_ + L"\\camera-rear", &camera);
  }
  if (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) status = ERROR_SUCCESS;
  if (status == ERROR_SUCCESS) status = Write(L"camera-rear", camera);
  if (status != ERROR_SUCCESS) return status;
  // The user's NFC reader markings (the `nfc-readers` file, nfc_session.h):
  // the system server reports android.hardware.nfc from them and the NFC host
  // serves only the readers they mark (docs/decisions/0099-nfc-reader-mode-over-pcsc.md).
  // The user writes this file by hand: one that cannot be read (UTF-16, a NUL,
  // oversized, a link) marks no reader and never stops the device.
  std::string nfc_readers;
  stage("data.desktop-resources.nfc-readers-snapshot");
  status = ReadFixed(data_.substr(0, data_.find_last_of(L'\\')) + L"\\nfc-readers", &nfc_readers);
  if ((status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) && ImpersonateLoggedOnUser(token_)) {
    struct Revert { ~Revert() { if (!RevertToSelf()) std::abort(); } } revert;
    status = ReadFixed(desktop_profile_ + L"\\nfc-readers", &nfc_readers);
  }
  if (status != ERROR_SUCCESS) nfc_readers.clear();
  status = Write(L"nfc-readers", nfc_readers);
  if (status != ERROR_SUCCESS) return status;
  stage("data.desktop-resources.state-ready");
  return Write(L"state.properties", "ready=true\ngeneration=" + generation + "\n");
}
DWORD DesktopResources::Create(HANDLE desktop, const std::wstring& selected_profile,
    const std::wstring& data, const std::wstring& runtime, PSID private_sid, PSID capability,
    std::unique_ptr<DesktopResources>* result, const char** startup_stage) try {
  const auto stage = [startup_stage](const char* name) { if (startup_stage) *startup_stage = name; };
  stage("data.desktop-resources.arguments");
  if (!desktop || !private_sid || !IsValidSid(private_sid) || !capability || !IsValidSid(capability) || !result || *result || data.size() < 3 ||
      data[1] != L':' || data[2] != L'\\' || data.find_first_of(L"/*?\"") != data.npos) return ERROR_INVALID_PARAMETER;
  auto value = std::unique_ptr<DesktopResources>(new DesktopResources);
  alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
  DWORD size = 0, session = 0;
  stage("data.desktop-resources.desktop-token");
  if (!GetTokenInformation(desktop, TokenUser, user, sizeof(user), &size) ||
      !GetTokenInformation(desktop, TokenSessionId, &session, sizeof(session), &size) || !session) return ERROR_ACCESS_DENIED;
  value->sid_ = Sid(reinterpret_cast<TOKEN_USER*>(user)->User.Sid);
  value->data_ = data; value->runtime_ = runtime; value->desktop_profile_ = selected_profile;
  if (value->desktop_profile_.empty()) {
    stage("data.desktop-resources.local-appdata");
    PWSTR path = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DONT_VERIFY, desktop, &path))) return ERROR_PATH_NOT_FOUND;
    value->desktop_profile_ = path; CoTaskMemFree(path); value->desktop_profile_ += L"\\Gesher";
  }
  HANDLE actual_raw = nullptr;
  stage("data.desktop-resources.wts-token");
  if (!WTSQueryUserToken(session, &actual_raw)) return GetLastError();
  Handle actual{actual_raw}; TOKEN_STATISTICS expected{}, found{};
  stage("data.desktop-resources.authentication-id");
  if (!GetTokenInformation(desktop, TokenStatistics, &expected, sizeof(expected), &size) ||
      !GetTokenInformation(actual_raw, TokenStatistics, &found, sizeof(found), &size) ||
      expected.AuthenticationId.LowPart != found.AuthenticationId.LowPart ||
      expected.AuthenticationId.HighPart != found.AuthenticationId.HighPart) return ERROR_ACCESS_DENIED;
  stage("data.desktop-resources.retain-token");
  // The locale helper's authenticated desktop launcher accepts a primary WTS
  // token and derives its ordinary restricted child. A primary token also
  // supports ImpersonateLoggedOnUser for the fixed proxy/settings queries.
  // CreateRestrictedToken preserves handle rights: its private working copy
  // needs ADJUST_DEFAULT for integrity/default-DACL restriction and ASSIGN_PRIMARY
  // for CreateProcessAsUser. No token handle is inherited into a child.
  constexpr DWORD rights = TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ADJUST_DEFAULT | TOKEN_ASSIGN_PRIMARY;
  if (!DuplicateTokenEx(desktop, rights, nullptr, SecurityImpersonation,
      TokenPrimary, &value->token_)) return GetLastError();
  stage("data.desktop-resources.stop-event");
  value->stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!value->stop_) return GetLastError();
  value->directory_ = data + L"\\system\\desktop-resources";
  for (size_t end = 3; end <= value->directory_.size();) {
    if (end > 3) {
      stage("data.desktop-resources.create-directory");
      const auto path = value->directory_.substr(0, end);
      if (!CreateDirectoryW(path.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return GetLastError();
    }
    const auto path = value->directory_.substr(0, end);
    stage("data.desktop-resources.pin-directory");
    HANDLE pin = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | READ_CONTROL,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (pin == INVALID_HANDLE_VALUE) return GetLastError();
    Handle owner{pin}; BY_HANDLE_FILE_INFORMATION info{};
    stage("data.desktop-resources.inspect-directory");
    if (!GetFileInformationByHandle(pin, &info)) return GetLastError();
    if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return ERROR_ACCESS_DENIED;
    value->directories_.push_back(pin); owner.value = nullptr;
    if (end == value->directory_.size()) break;
    end = value->directory_.find(L'\\', end + (end == 3 ? 0 : 1));
    if (end == std::wstring::npos) end = value->directory_.size();
  }
  stage("data.desktop-resources.capability-sid");
  const auto cap = Sid(capability);
  const auto reader = Sid(private_sid);
  if (cap.empty() || reader.empty()) return ERROR_INVALID_SID;
  // The private account and its AppContainer capability both need read
  // access. Keep publication SYSTEM-only, including inherited file ACLs.
  const auto policy = L"O:SYG:SYD:P(A;OICI;FA;;;SY)(A;OICI;0x1200a9;;;" + reader +
      L")(A;OICI;0x1200a9;;;" + cap + L")";
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  stage("data.desktop-resources.security-descriptor");
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(policy.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) return GetLastError();
  Local release{descriptor}; PSID owner = nullptr; PACL acl = nullptr; BOOL defaulted = FALSE, present = FALSE;
  if (!GetSecurityDescriptorOwner(descriptor, &owner, &defaulted) || !GetSecurityDescriptorDacl(descriptor, &present, &acl, &defaulted) || !present || !acl) return ERROR_INVALID_ACL;
  stage("data.desktop-resources.directory-acl");
  DWORD status = SetNamedSecurityInfoW(value->directory_.data(), SE_FILE_OBJECT,
      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
      owner, nullptr, acl, nullptr);
  if (status == ERROR_SUCCESS) status = value->RefreshNow(startup_stage);
  if (status != ERROR_SUCCESS) return status;
  stage("data.desktop-resources.worker-start");
  DesktopResources* worker = value.get();
  value->worker_ = std::thread([worker] {
    while (WaitForSingleObject(worker->stop_, 60000) == WAIT_TIMEOUT) {
      try { worker->RefreshNow(); } catch (...) {
        std::lock_guard lock(worker->refresh_mutex_); worker->Write(L"state.properties", "ready=false\n");
      }
    }
  });
  *result = std::move(value); return ERROR_SUCCESS;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
  catch (const std::system_error&) { return ERROR_NOT_READY; }
}
