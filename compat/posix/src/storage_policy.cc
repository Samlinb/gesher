// gesher-base: external storage policy enforcement (scoped storage,
// READ_MEDIA_*, READ/WRITE_EXTERNAL_STORAGE, and MANAGE_EXTERNAL_STORAGE).

#include "storage_policy.h"
#include <gesher/shared_storage_policy.h>

#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <windows.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "internal.h"
#include "rooted_storage_client.h"
#include "../../usb_storage/protected_runtime_client.h"

namespace gesher {
namespace {

using shared_storage_policy::StorageMode;
using shared_storage_policy::ParsePolicyContent;

struct PolicyCache {
  std::mutex mu;
  bool valid = false;
  std::wstring policy_path;
  std::string app_pkg;
  DWORD mtime_low = 0;
  DWORD mtime_high = 0;
  DWORD size_low = 0;
  DWORD size_high = 0;
  StorageMode mode = StorageMode::kScoped;
  int media_mask = 0;
};

PolicyCache& GetPolicyCache() {
  static PolicyCache* cache = new PolicyCache();
  return *cache;
}

struct PcStorageConfig {
  bool enabled = false;
  uint32_t drives_mask = 0;
};

struct PcStorageConfigCache {
  std::mutex mu;
  bool valid = false;
  std::wstring config_path;
  DWORD mtime_low = 0;
  DWORD mtime_high = 0;
  DWORD size_low = 0;
  DWORD size_high = 0;
  PcStorageConfig config;
};

PcStorageConfigCache& GetPcStorageConfigCache() {
  static PcStorageConfigCache* cache = new PcStorageConfigCache();
  return *cache;
}

bool IsDriveLetterChar(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

bool IsDriveLetterW(wchar_t c) {
  return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
}

std::wstring EnvDirToWindows(const char* env_val) {
  if (env_val == nullptr || env_val[0] == '\0') return {};
  if (strncmp(env_val, "/mnt/", 5) == 0 && IsDriveLetterChar(env_val[5]) &&
      (env_val[6] == '\0' || env_val[6] == '/')) {
    std::wstring rest = Widen(env_val + 6);
    for (wchar_t& c : rest) {
      if (c == L'/') c = L'\\';
    }
    return std::wstring(1, static_cast<wchar_t>(towupper(env_val[5]))) + L":" +
           (rest.empty() ? L"\\" : rest);
  }
  std::wstring out = Widen(env_val);
  for (wchar_t& c : out) {
    if (c == L'/') c = L'\\';
  }
  return out;
}

bool EqualsIgnoreCase(std::wstring_view a, std::wstring_view b) {
  return a.size() == b.size() && _wcsnicmp(a.data(), b.data(), a.size()) == 0;
}

bool StartsWithIgnoreCase(std::wstring_view s, std::wstring_view prefix) {
  return s.size() >= prefix.size() && _wcsnicmp(s.data(), prefix.data(), prefix.size()) == 0;
}

bool IsPathUnder(std::wstring_view path, std::wstring_view root) {
  if (root.empty()) return false;
  if (!root.empty() && root.back() == L'\\') {
    return StartsWithIgnoreCase(path, root);
  }
  return EqualsIgnoreCase(path, root) ||
         (path.size() > root.size() && path[root.size()] == L'\\' &&
          _wcsnicmp(path.data(), root.data(), root.size()) == 0);
}

wchar_t ExtractDriveLetterUpper(std::wstring_view path) {
  if (path.size() >= 3 && IsDriveLetterW(path[0]) && path[1] == L':' && path[2] == L'\\') {
    return static_cast<wchar_t>(towupper(path[0]));
  }
  return 0;
}

std::wstring WideEnvDirToWindows(const wchar_t* env_val) {
  if (env_val == nullptr || env_val[0] == L'\0') return {};
  std::wstring out(env_val);
  for (wchar_t& c : out) {
    if (c == L'/') c = L'\\';
  }
  return out;
}

bool IsUnsafeDeviceOrLoopbackPath(std::wstring_view p) {
  if (StartsWithIgnoreCase(p, L"\\\\?\\GLOBALROOT") ||
      StartsWithIgnoreCase(p, L"\\??\\GLOBALROOT") ||
      StartsWithIgnoreCase(p, L"\\\\.\\") ||
      StartsWithIgnoreCase(p, L"\\??\\")) {
    return true;
  }
  if (StartsWithIgnoreCase(p, L"\\\\localhost\\") ||
      StartsWithIgnoreCase(p, L"\\\\127.0.0.1\\") ||
      StartsWithIgnoreCase(p, L"\\\\[::1]\\")) {
    return true;
  }
  return false;
}

std::wstring ToWin32OpenPath(const std::wstring& p) {
  if (p.size() < MAX_PATH - 12 || p.rfind(L"\\\\?\\", 0) == 0) return p;
  if (p.rfind(L"\\\\", 0) == 0) return L"\\\\?\\UNC\\" + p.substr(2);
  if (p.size() >= 3 && IsDriveLetterW(p[0]) && p[1] == L':' && p[2] == L'\\') {
    return L"\\\\?\\" + p;
  }
  return p;
}

std::wstring LexicalCanonicalize(std::wstring p) {
  if (p.rfind(L"\\\\?\\UNC\\", 0) == 0) {
    p = L"\\\\" + p.substr(8);
  } else if (p.rfind(L"\\\\?\\", 0) == 0) {
    p = p.substr(4);
  }
  for (wchar_t& c : p) {
    if (c == L'/') c = L'\\';
  }
  const bool is_drive_abs =
      p.size() >= 3 && IsDriveLetterW(p[0]) && p[1] == L':' && p[2] == L'\\';
  const bool is_unc = p.size() >= 2 && p[0] == L'\\' && p[1] == L'\\';
  if (!is_drive_abs && !is_unc) {
    DWORD n = GetFullPathNameW(p.c_str(), 0, nullptr, nullptr);
    if (n > 0) {
      std::wstring full(n, L'\0');
      DWORD written = GetFullPathNameW(p.c_str(), n, full.data(), nullptr);
      if (written > 0 && written < n) {
        full.resize(written);
        p = std::move(full);
      }
    }
  }

  std::wstring root;
  size_t pos = 0;
  if (p.size() >= 2 && IsDriveLetterW(p[0]) && p[1] == L':') {
    root.push_back(static_cast<wchar_t>(towupper(p[0])));
    root += L":\\";
    pos = (p.size() >= 3 && p[2] == L'\\') ? 3 : 2;
  } else if (p.size() >= 2 && p[0] == L'\\' && p[1] == L'\\') {
    size_t s1 = p.find(L'\\', 2);
    if (s1 != std::wstring::npos) {
      size_t s2 = p.find(L'\\', s1 + 1);
      if (s2 == std::wstring::npos) {
        root = p + L'\\';
        pos = p.size();
      } else {
        root = p.substr(0, s2 + 1);
        pos = s2 + 1;
      }
    } else {
      root = L"\\\\";
      pos = 2;
    }
  }

  std::vector<std::wstring_view> parts;
  std::wstring_view view(p);
  while (pos < view.size()) {
    size_t next = view.find(L'\\', pos);
    std::wstring_view part =
        next == std::wstring_view::npos ? view.substr(pos) : view.substr(pos, next - pos);
    pos = next == std::wstring_view::npos ? view.size() : next + 1;
    if (part.empty() || part == L".") continue;
    if (part == L"..") {
      if (!parts.empty()) parts.pop_back();
      continue;
    }
    parts.push_back(part);
  }

  std::wstring out = root;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) out.push_back(L'\\');
    out.append(parts[i]);
  }
  if (out.size() > 3 && out.back() == L'\\') out.pop_back();
  return out;
}

std::wstring CanonicalizeWindowsPath(std::wstring_view input) {
  if (input.empty()) return {};
  if (IsUnsafeDeviceOrLoopbackPath(input)) return {};
  std::wstring lex = LexicalCanonicalize(std::wstring(input));
  if (lex.empty() || IsUnsafeDeviceOrLoopbackPath(lex)) return {};

  // Resolve the longest existing ancestor via GetFinalPathNameByHandleW to defeat
  // symlinks, NTFS junctions, and 8.3 short names.
  std::wstring cur = lex;
  std::vector<std::wstring> tail;
  for (;;) {
    std::wstring open_path = ToWin32OpenPath(cur);
    HANDLE h = CreateFileW(open_path.c_str(), FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
      wchar_t final_buf[32768];
      DWORD n = GetFinalPathNameByHandleW(h, final_buf, 32768,
                                          FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
      CloseHandle(h);
      if (n > 0 && n < 32768) {
        std::wstring resolved(final_buf, n);
        for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
          if (resolved.back() != L'\\') resolved.push_back(L'\\');
          resolved.append(*it);
        }
        return LexicalCanonicalize(std::move(resolved));
      }
      break;
    }
    size_t slash = cur.find_last_of(L'\\');
    if (slash == std::wstring::npos || slash <= 2) break;
    tail.push_back(cur.substr(slash + 1));
    cur.resize(slash);
  }
  return lex;
}

struct ProcessIdentity {
  std::string package;
  std::string uid;
  std::wstring data_root;
  std::wstring media_root;
  std::wstring media_nt_root;
  std::wstring policy_path;
  std::wstring pc_config_path;
  // Used only for accesses made through /storage/PC-* paths.
  std::wstring data_root_canonical;
  std::wstring user_profile;
  std::vector<std::wstring> runtime_roots;
};

extern "C" __declspec(dllexport) ProcessIdentity* gesher_storage_policy_owner_v1() {
  // The launcher calls this before entering guest code. Never consult mutable
  // process environment again to decide an application's authorization.
  static ProcessIdentity* identity = [] {
    auto* value = new ProcessIdentity();
    const char* package = getenv("GESHER_APP_PACKAGE");
    if (package) value->package = package;
    const char* uid = getenv("GESHER_UID");
    if (uid) value->uid = uid;
    value->data_root = EnvDirToWindows(getenv("ANDROID_DATA"));
    if (const wchar_t* root = _wgetenv(L"GESHER_STORAGE_MEDIA_NT_PATH")) value->media_nt_root = root;
    value->policy_path = value->data_root + L"\\system\\storage-policy\\" + Widen(value->package.c_str());
    if (usb_storage::ProtectedRuntimeEnabled()) value->policy_path += L"\\policy";
    if (!value->data_root.empty())
      value->media_root = CanonicalizeWindowsPath(value->data_root + L"\\media\\0");
    value->data_root_canonical = CanonicalizeWindowsPath(value->data_root);
    const wchar_t* desktop_profile = _wgetenv(L"GESHER_DESKTOP_USER_PROFILE");
    value->user_profile = CanonicalizeWindowsPath(WideEnvDirToWindows(desktop_profile&&*desktop_profile?desktop_profile:_wgetenv(L"USERPROFILE")));
    const wchar_t* desktop_resources = _wgetenv(L"GESHER_DESKTOP_RESOURCES");
    value->pc_config_path = desktop_resources&&*desktop_resources?std::wstring(desktop_resources)+L"\\pc-storage.properties":value->data_root+L"\\system\\pc-storage.properties";
    // Gesher's runtime (install directory, system image, ICU, time zones, logs)
    // is never reachable through a PC volume, wherever the user keeps it.
    std::vector<std::wstring> roots;
    for (const char* name : {"ANDROID_ROOT", "ANDROID_ART_ROOT", "ANDROID_I18N_ROOT",
                             "ANDROID_TZDATA_ROOT", "GESHER_LOGS"}) {
      roots.push_back(EnvDirToWindows(getenv(name)));
    }
    if (!value->data_root.empty()) roots.push_back(value->data_root + L"\\..\\logs");
    wchar_t exe[MAX_PATH];
    DWORD exe_len = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (exe_len > 0 && exe_len < MAX_PATH) {
      std::wstring dir(exe, exe_len);
      size_t slash = dir.find_last_of(L"\\/");
      if (slash != std::wstring::npos) roots.push_back(dir.substr(0, slash));
    }
    for (const std::wstring& root : roots) {
      std::wstring canonical = CanonicalizeWindowsPath(root);
      // A drive root or a directory holding the whole profile would hide every
      // PC volume; such a layout keeps only the other blocks.
      if (canonical.size() <= 3 ||
          (!value->user_profile.empty() && IsPathUnder(value->user_profile, canonical))) {
        continue;
      }
      value->runtime_roots.push_back(std::move(canonical));
    }
    return value;
  }();
  return identity;
}

const ProcessIdentity& Identity() {
  using Resolve = ProcessIdentity* (*)();
  static const auto resolve = [] {
    auto shared = reinterpret_cast<Resolve>(GetProcAddress(GetModuleHandleW(nullptr),
                                                            "gesher_storage_policy_owner_v1"));
    return shared ? shared : gesher_storage_policy_owner_v1;
  }();
  return *resolve();
}

void LoadPolicy(const std::wstring& policy_path, std::string_view app_pkg, std::string_view app_uid,
                StorageMode* out_mode, int* out_media_mask) {
  PolicyCache& cache = GetPolicyCache();
  std::lock_guard<std::mutex> lock(cache.mu);

  HANDLE h = CreateFileW(policy_path.c_str(), GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    cache.valid = false;
    *out_mode = StorageMode::kScoped;
    *out_media_mask = 0;
    return;
  }

  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(h, &info) ||
      (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
    CloseHandle(h);
    cache.valid = false;
    *out_mode = StorageMode::kScoped;
    *out_media_mask = 0;
    return;
  }

  FILETIME now_ft{};
  GetSystemTimeAsFileTime(&now_ft);
  ULARGE_INTEGER now_u{{now_ft.dwLowDateTime, now_ft.dwHighDateTime}};
  ULARGE_INTEGER mtime_u{{info.ftLastWriteTime.dwLowDateTime, info.ftLastWriteTime.dwHighDateTime}};
  const bool recent_write =
      now_u.QuadPart >= mtime_u.QuadPart && (now_u.QuadPart - mtime_u.QuadPart) < 20000000ULL;

  if (!recent_write && cache.valid && cache.policy_path == policy_path &&
      cache.app_pkg == app_pkg &&
      cache.mtime_low == info.ftLastWriteTime.dwLowDateTime &&
      cache.mtime_high == info.ftLastWriteTime.dwHighDateTime &&
      cache.size_low == info.nFileSizeLow && cache.size_high == info.nFileSizeHigh) {
    CloseHandle(h);
    *out_mode = cache.mode;
    *out_media_mask = cache.media_mask;
    return;
  }

  StorageMode mode = StorageMode::kScoped;
  int media_mask = 0;
  bool read_complete = false;
  if (info.nFileSizeHigh == 0 && info.nFileSizeLow <= 65536) {
    std::string buf(info.nFileSizeLow, '\0');
    DWORD total = 0;
    while (total < info.nFileSizeLow) {
      DWORD chunk = 0;
      if (!ReadFile(h, buf.data() + total, info.nFileSizeLow - total, &chunk, nullptr) ||
          chunk == 0) {
        break;
      }
      total += chunk;
    }
    read_complete = total == info.nFileSizeLow;
    if (!read_complete || !ParsePolicyContent(buf, app_pkg, app_uid, &mode, &media_mask)) {
      mode = StorageMode::kScoped;
      media_mask = 0;
    }
  }
  CloseHandle(h);

  cache.valid = !recent_write && read_complete;
  cache.policy_path = policy_path;
  cache.app_pkg = std::string(app_pkg);
  cache.mtime_low = info.ftLastWriteTime.dwLowDateTime;
  cache.mtime_high = info.ftLastWriteTime.dwHighDateTime;
  cache.size_low = info.nFileSizeLow;
  cache.size_high = info.nFileSizeHigh;
  cache.mode = mode;
  cache.media_mask = media_mask;

  *out_mode = mode;
  *out_media_mask = media_mask;
}

std::string_view TrimAscii(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
  return s;
}

bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (tolower(static_cast<unsigned char>(a[i])) != tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

PcStorageConfig ParsePcStorageConfig(std::string_view content) {
  PcStorageConfig cfg;
  size_t pos = 0;
  while (pos < content.size()) {
    size_t nl = content.find('\n', pos);
    std::string_view line =
        nl == std::string_view::npos ? content.substr(pos) : content.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? content.size() : nl + 1;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    line = TrimAscii(line);
    if (line.empty() || line[0] == '#') continue;
    size_t eq = line.find('=');
    if (eq == std::string_view::npos) continue;
    std::string_view key = TrimAscii(line.substr(0, eq));
    std::string_view val = TrimAscii(line.substr(eq + 1));
    if (key == "pc_storage_enabled") {
      cfg.enabled = EqualsIgnoreCaseAscii(val, "true");
    } else if (key == "pc_drives") {
      size_t dpos = 0;
      while (dpos < val.size()) {
        size_t comma = val.find(',', dpos);
        std::string_view tok = TrimAscii(
            comma == std::string_view::npos ? val.substr(dpos) : val.substr(dpos, comma - dpos));
        dpos = comma == std::string_view::npos ? val.size() : comma + 1;
        if ((tok.size() == 1 || (tok.size() == 2 && tok[1] == ':')) &&
            IsDriveLetterChar(tok[0])) {
          char upper = static_cast<char>(toupper(static_cast<unsigned char>(tok[0])));
          cfg.drives_mask |= (1u << (upper - 'A'));
        }
      }
    }
  }
  return cfg;
}

PcStorageConfig LoadPcStorageConfig(const std::wstring& config_path) {
  PcStorageConfigCache& cache = GetPcStorageConfigCache();
  std::lock_guard<std::mutex> lock(cache.mu);

  HANDLE h = CreateFileW(config_path.c_str(), GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    cache.valid = false;
    return {};
  }

  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(h, &info) ||
      (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
    CloseHandle(h);
    cache.valid = false;
    return {};
  }

  FILETIME now_ft{};
  GetSystemTimeAsFileTime(&now_ft);
  ULARGE_INTEGER now_u{{now_ft.dwLowDateTime, now_ft.dwHighDateTime}};
  ULARGE_INTEGER mtime_u{{info.ftLastWriteTime.dwLowDateTime, info.ftLastWriteTime.dwHighDateTime}};
  const bool recent_write =
      now_u.QuadPart >= mtime_u.QuadPart && (now_u.QuadPart - mtime_u.QuadPart) < 20000000ULL;

  if (!recent_write && cache.valid && cache.config_path == config_path &&
      cache.mtime_low == info.ftLastWriteTime.dwLowDateTime &&
      cache.mtime_high == info.ftLastWriteTime.dwHighDateTime &&
      cache.size_low == info.nFileSizeLow && cache.size_high == info.nFileSizeHigh) {
    CloseHandle(h);
    return cache.config;
  }

  PcStorageConfig cfg;
  bool read_complete = false;
  if (info.nFileSizeHigh == 0 && info.nFileSizeLow <= 65536) {
    std::string buf(info.nFileSizeLow, '\0');
    DWORD total = 0;
    while (total < info.nFileSizeLow) {
      DWORD chunk = 0;
      if (!ReadFile(h, buf.data() + total, info.nFileSizeLow - total, &chunk, nullptr) ||
          chunk == 0) {
        break;
      }
      total += chunk;
    }
    read_complete = total == info.nFileSizeLow;
    if (read_complete) {
      cfg = ParsePcStorageConfig(buf);
    }
  }
  CloseHandle(h);

  cache.valid = !recent_write && read_complete;
  cache.config_path = config_path;
  cache.mtime_low = info.ftLastWriteTime.dwLowDateTime;
  cache.mtime_high = info.ftLastWriteTime.dwHighDateTime;
  cache.size_low = info.nFileSizeLow;
  cache.size_high = info.nFileSizeHigh;
  cache.config = cfg;
  return cfg;
}

bool MatchesExtensionList(std::wstring_view ext, const wchar_t* const* list, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    if (EqualsIgnoreCase(ext, list[i])) return true;
  }
  return false;
}

bool IsAllowedMediaFile(const std::wstring& canon_path, int media_mask, AccessKind kind) {
  std::wstring open_path = ToWin32OpenPath(canon_path);
  DWORD attrs = GetFileAttributesW(open_path.c_str());
  if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
    return true;
  }
  if (media_mask == 0) return false;

  size_t slash = canon_path.find_last_of(L'\\');
  std::wstring_view name =
      slash == std::wstring::npos ? std::wstring_view(canon_path)
                                  : std::wstring_view(canon_path).substr(slash + 1);
  size_t dot = name.find_last_of(L'.');
  if (dot == std::wstring_view::npos || dot + 1 >= name.size()) {
    // Missing path without an extension: let stat/opendir surface ENOENT instead of EACCES.
    DWORD err = attrs == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
    return attrs == INVALID_FILE_ATTRIBUTES &&
           (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) &&
           kind == AccessKind::kStat;
  }

  return shared_storage_policy::HasMediaExtension(name, media_mask);
}

bool AllowSharedStorage(const std::wstring& canon_path, bool is_root_or_android_dir,
                        StorageMode mode, int media_mask, AccessKind kind) {
  if (kind == AccessKind::kWrite) {
    return mode == StorageMode::kManager || mode == StorageMode::kLegacyRw;
  }
  switch (mode) {
    case StorageMode::kManager:
    case StorageMode::kLegacyRw:
    case StorageMode::kLegacyRo:
      return true;
    case StorageMode::kMediaRo:
      return is_root_or_android_dir || IsAllowedMediaFile(canon_path, media_mask, kind);
    case StorageMode::kScoped:
      return kind == AccessKind::kStat && is_root_or_android_dir;
  }
  return false;
}

bool CheckSharedStoragePolicy(const ProcessIdentity& identity, const std::wstring& canon_path,
                              bool is_root_or_android_dir, AccessKind kind) {
  StorageMode mode = StorageMode::kScoped;
  int media_mask = 0;
  LoadPolicy(identity.policy_path, identity.package, identity.uid, &mode, &media_mask);

  if (!AllowSharedStorage(canon_path, is_root_or_android_dir, mode, media_mask, kind)) {
    errno = EACCES;
    return false;
  }
  return true;
}

bool CheckCanonicalPath(const ProcessIdentity& identity, const std::wstring& canon_path,
                        AccessKind kind) {
  const std::wstring& media_root = identity.media_root;
  if (media_root.empty() || canon_path.empty()) {
    errno = EACCES;
    return false;
  }

  std::wstring pkg_w = Widen(identity.package.c_str());

  std::wstring_view rel;
  if (canon_path.size() == media_root.size() &&
      _wcsicmp(canon_path.c_str(), media_root.c_str()) == 0) {
    rel = L"";
  } else if (canon_path.size() > media_root.size() &&
             canon_path[media_root.size()] == L'\\' &&
             _wcsnicmp(canon_path.c_str(), media_root.c_str(), media_root.size()) == 0) {
    rel = std::wstring_view(canon_path).substr(media_root.size() + 1);
  } else {
    return true;  // Outside $ANDROID_DATA/media/0.
  }

  std::vector<std::wstring_view> comps;
  size_t pos = 0;
  while (pos < rel.size()) {
    size_t next = rel.find(L'\\', pos);
    std::wstring_view part =
        next == std::wstring_view::npos ? rel.substr(pos) : rel.substr(pos, next - pos);
    pos = next == std::wstring_view::npos ? rel.size() : next + 1;
    if (!part.empty()) comps.push_back(part);
  }

  // Android/data, Android/obb, and Android/media handling.
  bool is_root_or_android_dir = comps.empty();
  if (!comps.empty() && EqualsIgnoreCase(comps[0], L"Android")) {
    if (comps.size() == 1) {
      is_root_or_android_dir = true;
    } else if (EqualsIgnoreCase(comps[1], L"data") || EqualsIgnoreCase(comps[1], L"obb")) {
      if (comps.size() == 2) {
        if (kind == AccessKind::kStat) return true;
        errno = EACCES;
        return false;
      }
      if (EqualsIgnoreCase(comps[2], pkg_w)) return true;
      errno = EACCES;
      return false;
    } else if (EqualsIgnoreCase(comps[1], L"media")) {
      if (comps.size() >= 3 && EqualsIgnoreCase(comps[2], pkg_w)) return true;
      // Android/media and Android/media/<other> fall through to shared storage rules.
    }
  }

  return CheckSharedStoragePolicy(identity, canon_path, is_root_or_android_dir, kind);
}

// An access made through a /storage/PC-* path (docs/pc-storage.md), on the
// canonical object it reaches: a junction or symbolic link inside a PC volume
// is judged by where it leads. CheckCanonicalPath has already applied shared
// storage's own rules; other paths keep that function's behaviour alone.
bool CheckPcStoragePath(const ProcessIdentity& identity, const std::wstring& canon_path,
                        AccessKind kind) {
  if (canon_path.empty()) return errno = EACCES, false;
  if (!identity.media_root.empty() && IsPathUnder(canon_path, identity.media_root)) return true;
  std::wstring pkg_w = Widen(identity.package.c_str());
  const std::wstring& data_root = identity.data_root_canonical;
  if (!pkg_w.empty() && !data_root.empty() &&
      (IsPathUnder(canon_path, data_root + L"\\data\\" + pkg_w) ||
       IsPathUnder(canon_path, data_root + L"\\user_de\\0\\" + pkg_w))) {
    return true;
  }
  if (IsBlockedPcSystemPath(canon_path, data_root, identity.user_profile)) {
    return errno = EACCES, false;
  }
  for (const std::wstring& root : identity.runtime_roots) {
    if (IsPathUnder(canon_path, root)) return errno = EACCES, false;
  }
  PcStorageConfig pc = LoadPcStorageConfig(identity.pc_config_path);
  if (!pc.enabled) return errno = EACCES, false;
  const bool in_user_profile =
      !identity.user_profile.empty() && IsPathUnder(canon_path, identity.user_profile);
  const wchar_t drive = ExtractDriveLetterUpper(canon_path);
  const bool in_allowed_drive = drive != 0 && (pc.drives_mask & (1u << (drive - L'A'))) != 0;
  if (!in_user_profile && !in_allowed_drive) return errno = EACCES, false;
  // A volume's root is visible to stat, as shared storage's root is.
  const bool volume_root = (in_user_profile && EqualsIgnoreCase(canon_path, identity.user_profile)) ||
                           (in_allowed_drive && canon_path.size() == 3);
  return CheckSharedStoragePolicy(identity, canon_path, volume_root, kind);
}

// Mapped Windows names of recent /storage/PC-* paths on this thread, so the
// policy check that follows a mapping knows the access came through a PC
// volume; a later handle check of the same operation applies the PC rules to
// the object actually opened. The pending handle check is used once, and only
// for a handle on the object the PC name reaches: a descriptor-only operation
// (futimens, fchmod, fgetxattr) on another file keeps the ordinary policy.
struct PcStorageAccess {
  std::wstring mapped[4];
  unsigned next = 0;
  bool handle_pending = false;
  std::wstring pending_path;   // the mapped Windows name that was checked
  std::wstring pending_canon;  // its canonical form at the path check
};

PcStorageAccess& ThreadPcStorageAccess() {
  thread_local PcStorageAccess access;
  return access;
}

bool TakePcStorageMapping(const std::wstring& windows_path) {
  for (std::wstring& mapped : ThreadPcStorageAccess().mapped) {
    if (!mapped.empty() && mapped == windows_path) {
      mapped.clear();
      return true;
    }
  }
  return false;
}

bool SameFileObject(HANDLE handle, const BY_HANDLE_FILE_INFORMATION& info, const std::wstring& name,
                    DWORD flags) {
  HANDLE other = CreateFileW(name.c_str(), FILE_READ_ATTRIBUTES,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | flags, nullptr);
  if (other == INVALID_HANDLE_VALUE) return false;
  BY_HANDLE_FILE_INFORMATION other_info{};
  const bool same = other != handle && GetFileInformationByHandle(other, &other_info) &&
                    other_info.dwVolumeSerialNumber == info.dwVolumeSerialNumber &&
                    other_info.nFileIndexHigh == info.nFileIndexHigh &&
                    other_info.nFileIndexLow == info.nFileIndexLow;
  CloseHandle(other);
  return same;
}

// True when `handle` is the object the pending PC name reaches: its canonical
// path is the one checked, or (a junction or link replaced since) the name
// opens the same file, followed or not.
bool HandleReachedThroughPcName(HANDLE handle, const std::wstring& canon,
                                const PcStorageAccess& access) {
  if (EqualsIgnoreCase(canon, access.pending_canon)) return true;
  BY_HANDLE_FILE_INFORMATION info{};
  if (access.pending_path.empty() || !GetFileInformationByHandle(handle, &info)) return false;
  return SameFileObject(handle, info, access.pending_path, 0) ||
         SameFileObject(handle, info, access.pending_path, FILE_FLAG_OPEN_REPARSE_POINT);
}

}  // namespace

extern "C" void gesher_storage_policy_anchor_v1() {}

void NotePcStorageMapping(const std::wstring& windows_path) {
  PcStorageAccess& access = ThreadPcStorageAccess();
  access.mapped[access.next++ % 4] = windows_path;
}
bool HasPcStorageMapping(const std::wstring& windows_path) {
  const auto& access = ThreadPcStorageAccess();
  if (access.handle_pending && access.pending_path == windows_path) return true;
  return std::any_of(std::begin(access.mapped),std::end(access.mapped),[&](const auto& path) { return !path.empty() && path == windows_path; });
}

void ForgetPcStorageMapping(const std::wstring& windows_path) {
  for (std::wstring& mapped : ThreadPcStorageAccess().mapped) {
    if (!mapped.empty() && mapped == windows_path) mapped.clear();
  }
}

bool PcStorageVolumeExposed(std::string_view volume) {
  std::wstring data_root = ExternalStorageDataRoot();
  if (data_root.empty()) return false;
  while (!data_root.empty() && (data_root.back() == L'\\' || data_root.back() == L'/')) {
    data_root.pop_back();
  }
  PcStorageConfig pc = LoadPcStorageConfig(Identity().pc_config_path);
  if (!pc.enabled) return false;
  if (volume == "USER") return true;
  return volume.size() == 1 && volume[0] >= 'A' && volume[0] <= 'Z' &&
         (pc.drives_mask & (1u << (volume[0] - 'A'))) != 0;
}

namespace {

bool IsBlockedUserProfileEntry(std::wstring_view entry) {
  static constexpr const wchar_t* kBlockedUserEntries[] = {
      L"AppData", L".ssh", L".gnupg", L".aws", L".kube", L".azure",
      L".android", L".docker", L".config", L".git-credentials", L".netrc", L"_netrc",
  };
  return MatchesExtensionList(entry, kBlockedUserEntries,
                              sizeof(kBlockedUserEntries) / sizeof(kBlockedUserEntries[0])) ||
         StartsWithIgnoreCase(entry, L"ntuser.dat");
}

}  // namespace

bool IsBlockedPcSystemPath(const std::wstring& canon_path, const std::wstring& data_root) {
  return IsBlockedPcSystemPath(canon_path, data_root, L"");
}

bool IsBlockedPcSystemPath(const std::wstring& canon_path, const std::wstring& data_root,
                           const std::wstring& user_profile) {
  if (canon_path.empty()) return false;
  std::wstring norm_path = LexicalCanonicalize(canon_path);
  if (norm_path.empty()) return false;

  if (!data_root.empty()) {
    std::wstring norm_data = LexicalCanonicalize(data_root);
    // Everything under $ANDROID_DATA is Gesher's internal state (other apps'
    // private data, settings, property areas), as PcStorageSettings treats it;
    // callers admit shared storage and the app's own directories first.
    if (!norm_data.empty() && IsPathUnder(norm_path, norm_data)) return true;
  }

  if (!user_profile.empty()) {
    std::wstring norm_profile = LexicalCanonicalize(user_profile);
    if (!norm_profile.empty() && IsPathUnder(norm_path, norm_profile) &&
        !EqualsIgnoreCase(norm_path, norm_profile)) {
      size_t start = norm_profile.back() == L'\\' ? norm_profile.size() : norm_profile.size() + 1;
      std::wstring_view rel = std::wstring_view(norm_path).substr(start);
      size_t slash = rel.find(L'\\');
      std::wstring_view first = slash == std::wstring_view::npos ? rel : rel.substr(0, slash);
      if (IsBlockedUserProfileEntry(first)) {
        return true;
      }
    }
  }

  if (ExtractDriveLetterUpper(norm_path) == 0) return false;

  std::vector<std::wstring_view> comps;
  std::wstring_view view(norm_path);
  size_t pos = 3;
  while (pos < view.size()) {
    size_t next = view.find(L'\\', pos);
    std::wstring_view part =
        next == std::wstring_view::npos ? view.substr(pos) : view.substr(pos, next - pos);
    pos = next == std::wstring_view::npos ? view.size() : next + 1;
    if (!part.empty()) comps.push_back(part);
  }
  if (comps.empty()) return false;

  static constexpr const wchar_t* kBlockedRootDirs[] = {
      L"Windows",
      L"Program Files",
      L"Program Files (x86)",
      L"ProgramData",
      L"Recovery",
      L"$Recycle.Bin",
      L"System Volume Information",
      L"Boot",
      L"EFI",
      L"PerfLogs",
      L"MSOCache",
  };
  if (MatchesExtensionList(comps[0], kBlockedRootDirs,
                           sizeof(kBlockedRootDirs) / sizeof(kBlockedRootDirs[0]))) {
    return true;
  }

  if (comps.size() == 1) {
    static constexpr const wchar_t* kBlockedRootFiles[] = {
        L"pagefile.sys", L"hiberfil.sys", L"swapfile.sys",
        L"bootmgr",      L"BOOTNXT",      L"bootmgr.efi",
    };
    if (MatchesExtensionList(comps[0], kBlockedRootFiles,
                             sizeof(kBlockedRootFiles) / sizeof(kBlockedRootFiles[0]))) {
      return true;
    }
  }

  if (comps.size() >= 3 && EqualsIgnoreCase(comps[0], L"Users") &&
      IsBlockedUserProfileEntry(comps[2])) {
    return true;
  }

  return false;
}

void InitializeExternalStoragePolicy() { (void)Identity(); }

std::wstring ExternalStorageDataRoot() {
  const ProcessIdentity& identity = Identity();
  return identity.package.empty() ? EnvDirToWindows(getenv("ANDROID_DATA")) : identity.data_root;
}

const std::wstring& ExternalStorageMediaNtRoot() { return Identity().media_nt_root; }
std::wstring ExternalStorageUserProfile() {
  const ProcessIdentity& identity = Identity();
  return identity.package.empty() ? WideEnvDirToWindows(_wgetenv(L"USERPROFILE"))
                                  : identity.user_profile;
}

std::wstring ExternalStorageChildEnvironment(const wchar_t* environment) {
  const ProcessIdentity& identity = Identity();
  if (identity.package.empty()) return {};
  std::vector<std::wstring> entries;
  for (const wchar_t* item = environment; item && *item; item += wcslen(item) + 1) {
    std::wstring_view entry(item);
    const auto name = entry.substr(0, entry.find(L'=', 1));
    if (!EqualsIgnoreCase(name, L"GESHER_APP_PACKAGE") &&
        !EqualsIgnoreCase(name, L"GESHER_UID") && !EqualsIgnoreCase(name, L"ANDROID_DATA") &&
        !EqualsIgnoreCase(name, L"GESHER_STORAGE_MEDIA_NT_PATH"))
      entries.emplace_back(entry);
  }
  entries.push_back(L"GESHER_APP_PACKAGE=" + Widen(identity.package.c_str()));
  entries.push_back(L"GESHER_UID=" + Widen(identity.uid.c_str()));
  entries.push_back(L"ANDROID_DATA=" + identity.data_root);
  if (!identity.media_nt_root.empty())
    entries.push_back(L"GESHER_STORAGE_MEDIA_NT_PATH=" + identity.media_nt_root);
  std::sort(entries.begin(), entries.end(), [](const std::wstring& a, const std::wstring& b) {
    return _wcsicmp(a.c_str(), b.c_str()) < 0;
  });
  std::wstring block;
  for (const auto& entry : entries) { block += entry; block += L'\0'; }
  block += L'\0';
  return block;
}

bool CheckExternalStorageAccess(const std::wstring& windows_path, AccessKind kind) {
  const ProcessIdentity& identity = Identity();
  // Installed shared/PC storage is authorized on the actual WTS-opened object
  // by the authenticated broker; a lowbox cannot preflight desktop ACLs.
  if (!identity.package.empty() && storage_root::Lookup(windows_path).IsBrokeredShared()) return true;
  // Each path check starts an operation's authorization; only a path mapped
  // from /storage/PC-* carries the PC rules on to that operation's handle check.
  const bool via_pc = TakePcStorageMapping(windows_path);
  PcStorageAccess& access = ThreadPcStorageAccess();
  access.handle_pending = false;
  access.pending_path.clear();
  access.pending_canon.clear();
  if (identity.package.empty()) return true;
  // The installed broker authorizes the operation on its exact file object.
  // In a lowbox, a DOS GetFileAttributes preflight cannot tell a permitted
  // shared directory from a file the broker must keep private.
  if (storage_root::Lookup(windows_path).IsInstalledMedia()) return true;
  const std::wstring canon = CanonicalizeWindowsPath(windows_path);
  if (!CheckCanonicalPath(identity, canon, kind)) return false;
  if (!via_pc) return true;
  if (!CheckPcStoragePath(identity, canon, kind)) return false;
  access.handle_pending = true;
  access.pending_path = windows_path;
  access.pending_canon = canon;
  return true;
}

bool CheckExternalStorageHandle(HANDLE handle, AccessKind kind) {
  const ProcessIdentity& identity = Identity();
  if (identity.package.empty() || GetFileType(handle) != FILE_TYPE_DISK) return true;
  wchar_t path[32768];
  DWORD length = GetFinalPathNameByHandleW(handle, path, 32768,
                                           FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  std::wstring canon;
  if (length && length < 32768) {
    canon = LexicalCanonicalize(std::wstring(path, length));
  } else if (auto rooted = storage_root::DescriptorPath(handle); !rooted.empty()) {
    // Standalone descriptors carry their sealed root without a DOS mapping.
    canon = LexicalCanonicalize(std::move(rooted));
  } else {
    const auto& root = identity.media_nt_root;
    if (identity.media_root.empty() || !StartsWithIgnoreCase(root, L"\\Device\\"))
      return errno = EACCES, false;
    length = GetFinalPathNameByHandleW(handle, path, 32768, FILE_NAME_NORMALIZED | VOLUME_NAME_NT);
    if (!length || length >= 32768) return errno = EACCES, false;
    const std::wstring_view actual(path, length);
    if (!StartsWithIgnoreCase(actual, L"\\Device\\")) return errno = EACCES, false;
    if (!StartsWithIgnoreCase(actual, root) ||
        (actual.size() > root.size() && actual[root.size()] != L'\\')) {
      // No DOS or broker identity is available for an unrelated object. A
      // pending PC-volume operation needs that identity to enforce its rules.
      if (ThreadPcStorageAccess().handle_pending) return errno = EACCES, false;
      return true;
    }
    canon = identity.media_root + std::wstring(actual.substr(root.size()));
  }
  if (!CheckCanonicalPath(identity, canon, kind)) return false;
  PcStorageAccess& access = ThreadPcStorageAccess();
  if (!access.handle_pending) return true;
  access.handle_pending = false;
  return !HandleReachedThroughPcName(handle, canon, access) ||
         CheckPcStoragePath(identity, canon, kind);
}

}  // namespace gesher

#ifdef GESHER_FORK_LOCK
// The policy cache is process-local state. Rebuild its lock in a forked child
// just like the filesystem caches registered by the rest of gesher_posix.
GESHER_FORK_LOCK(gesher::kForkOrderSubsystem, std::mutex, gesher::GetPolicyCache().mu);
GESHER_FORK_LOCK(gesher::kForkOrderSubsystem, std::mutex, gesher::GetPcStorageConfigCache().mu);
#endif
