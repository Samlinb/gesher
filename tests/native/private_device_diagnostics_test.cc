// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Real Windows file operations against disposable fixtures; no service or boot.
#include "../../compat/usb_storage/private_device_diagnostics.cc"
#include <cstdio>
#include <stdexcept>
namespace {
void Check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
void Put(const std::wstring& path, const std::string& bytes) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
  Check(file != INVALID_HANDLE_VALUE, "create fixture");
  DWORD written = 0;
  const bool ok = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) && written == bytes.size();
  CloseHandle(file); Check(ok, "write fixture");
}
std::string Read(const std::wstring& path) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  Check(file != INVALID_HANDLE_VALUE, "read fixture");
  const DWORD size = GetFileSize(file, nullptr); std::string bytes(size, '\0'); DWORD read = 0;
  const bool ok = ReadFile(file, bytes.data(), size, &read, nullptr) && read == size;
  CloseHandle(file); Check(ok, "read all bytes"); return bytes;
}
}
int wmain() try {
  using namespace gesher::usb_storage;
  HANDLE token = nullptr;
  Check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_IMPERSONATE, &token) != FALSE, "desktop token");
  Handle desktop(token);
  wchar_t temporary[32768]{};
  Check(GetTempPathW(static_cast<DWORD>(std::size(temporary)), temporary) != 0, "temp directory");
  const auto root = std::wstring(temporary) + L"gesher-diagnostics-test-" + std::to_wstring(GetCurrentProcessId());
  Check(CreateDirectoryW(root.c_str(), nullptr) != FALSE, "fresh fixture root");
  const std::string bytes(5 * 1024 * 1024 + 17, 'x');
  const auto source = root + L"\\source.log", copied = root + L"\\copied.log", link = root + L"\\link.log";
  Put(source, bytes);
  Check(CopyLog(source, copied, token) == ERROR_SUCCESS, "stream log beyond reply limit");
  Check(Read(copied) == bytes && Read(source) == bytes, "all bytes copied, source unchanged");
  Check(CopyLog(source, copied, token) == ERROR_FILE_EXISTS, "never overwrite destination");
  Check(CreateHardLinkW(link.c_str(), source.c_str(), nullptr) != FALSE, "fixture hardlink");
  Check(CopyLog(link, root + L"\\rejected.log", token) == ERROR_CANT_ACCESS_FILE, "reject hard-linked sources");
  Check(DeleteFileW(link.c_str()) != FALSE, "remove fixture link");
  Check(CopyLog(root, root + L"\\rejected.log", token) != ERROR_SUCCESS, "reject source directories");
  std::wstring hash;
  Check(ProfileHash({}, &hash) == ERROR_SUCCESS && hash == L"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "native default profile hash");
  PrivateDeviceRequest request; request.operation = PrivateDeviceOperation::kLogsLocation;
  std::string report;
  Check(PrivateDeviceDiagnostics(request, root, L"S-1-5-21-0-0-0-999999", token, &report) == ERROR_SUCCESS &&
      report.find("desktop-" + Utf8(hash) + "\\logs\n") != std::string::npos, "resolve stopped runtime without boot");
  Put(root + L"\\protected-startup.log", "startup fixture");
  Put(root + L"\\protected-installation.log", "installation fixture");
  request.operation = PrivateDeviceOperation::kExportLogs;
  const auto output = root + L"\\collected";
  request.arguments.emplace_back(output.begin(), output.end()); report.clear();
  Check(PrivateDeviceDiagnostics(request, root, L"S-1-5-21-0-0-0-999999", token, &report) != ERROR_SUCCESS, "missing runtime reported as partial");
  Check(Read(output + L"\\broker-protected-startup.log") == "startup fixture", "collect broker before unavailable runtime");
  Check(Read(output + L"\\collection.tsv") == report, "persist partial collection report for UAC caller");
  for (const auto* leaf : {L"broker-protected-startup.log", L"broker-protected-installation.log", L"collection.tsv"})
    Check(DeleteFileW((output + L"\\" + leaf).c_str()) != FALSE, "remove output fixture");
  Check(RemoveDirectoryW(output.c_str()) != FALSE, "remove output directory");
  for (const auto* leaf : {L"source.log", L"copied.log", L"protected-startup.log", L"protected-installation.log"})
    Check(DeleteFileW((root + L"\\" + leaf).c_str()) != FALSE, "remove source fixture");
  Check(RemoveDirectoryW(root.c_str()) != FALSE, "remove fixture directory");
  std::puts("PASS: stopped-runtime diagnostics, full streaming, partial reporting, hardlinks and no overwrite"); return 0;
} catch (const std::exception& error) { std::fprintf(stderr, "%s (win32=%lu)\n", error.what(), GetLastError()); return 1; }
