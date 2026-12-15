// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Closed filesystem operations under the actual WTS user's restricted token.
// No private runtime token or process-duplication authority enters this host.
#include "../devsvc/devsvc_win32.h"
#include "../devsvc/url_handlers_win.h"
#include "../locale/preferred_languages.h"
#include "desktop_filesystem_wire.h"
#include "desktop_location.h"
#include "desktop_media_wire.h"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <gesher/binder_bootstrap.h>
#include <gesher/rooted_storage.h>
#include <gesher/shared_storage_policy.h>
#include <memory>
#include <string>
#include <userenv.h>
#include <vector>
#include <windows.h>
namespace fs = gesher::binder::desktop_filesystem_wire;
namespace media = gesher::binder::desktop_media_wire;
namespace rooted = gesher::rooted_storage;
namespace {
struct Close {
  void operator()(void *value) const {
    if (value && value != INVALID_HANDLE_VALUE)
      CloseHandle(value);
  }
};
using File = std::unique_ptr<void, Close>;
std::u16string U16(const std::wstring &value) {
  return {value.begin(), value.end()};
}
DWORD Error(int error) {
  switch (error) {
  case 0:
    return 0;
  case EACCES:
    return ERROR_ACCESS_DENIED;
  case ENOENT:
    return ERROR_FILE_NOT_FOUND;
  case EEXIST:
    return ERROR_ALREADY_EXISTS;
  case ENOTEMPTY:
    return ERROR_DIR_NOT_EMPTY;
  case EXDEV:
    return ERROR_NOT_SAME_DEVICE;
  case ENOTDIR:
  case EISDIR:
    return ERROR_DIRECTORY;
  case ELOOP:
    return ERROR_CANT_ACCESS_FILE;
  case EINVAL:
    return ERROR_INVALID_PARAMETER;
  default:
    return ERROR_IO_DEVICE;
  }
}
std::wstring Canonical(HANDLE file) {
  DWORD size = GetFinalPathNameByHandleW(
      file, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  if (!size || size > 32768)
    return {};
  std::wstring result(size, L'\0');
  DWORD used = GetFinalPathNameByHandleW(
      file, result.data(), size, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  if (!used || used >= size)
    return {};
  result.resize(used);
  if (result.starts_with(L"\\\\?\\UNC\\"))
    result = L"\\\\" + result.substr(8);
  else if (result.starts_with(L"\\\\?\\"))
    result.erase(0, 4);
  while (result.size() > 3 && result.back() == L'\\')
    result.pop_back();
  return result;
}
std::wstring Absolute(const std::wstring &path) {
  if (path.empty() || path.find(L'\0') != path.npos ||
      path.starts_with(L"\\\\.\\") || path.starts_with(L"\\\\?\\"))
    return {};
  DWORD size = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
  if (!size || size > 32768)
    return {};
  std::wstring value(size, L'\0');
  DWORD used = GetFullPathNameW(path.c_str(), size, value.data(), nullptr);
  if (!used || used >= size)
    return {};
  value.resize(used);
  while (value.size() > 3 && value.back() == L'\\')
    value.pop_back();
  return value;
}
DWORD Checked(const std::wstring &path, DWORD access, File *result) {
  auto expected = Absolute(path);
  if (expected.empty())
    return ERROR_INVALID_NAME;
  File opened(CreateFileW(
      expected.c_str(), access,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
      nullptr));
  if (opened.get() == INVALID_HANDLE_VALUE)
    return GetLastError();
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(opened.get(), &info))
    return GetLastError();
  if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
    return ERROR_CANT_ACCESS_FILE;
  const auto canonical = Canonical(opened.get());
  if (canonical.empty()) return ERROR_CANT_ACCESS_FILE;
  if (CompareStringOrdinal(expected.c_str(), -1, canonical.c_str(), -1, TRUE) != CSTR_EQUAL) {
    // Expand DOS 8.3 names only when the spellings differ. Ordinary metadata
    // access must not acquire GetLongPathName's extra parent-list requirement.
    // This expands names, not reparse targets: redirected ancestors still
    // differ from the actual final path and remain rejected.
    DWORD size = GetLongPathNameW(expected.c_str(), nullptr, 0);
    if (!size || size > 32768) return size ? ERROR_FILENAME_EXCED_RANGE : GetLastError();
    std::wstring long_name(size, L'\0');
    DWORD used = GetLongPathNameW(expected.c_str(), long_name.data(), size);
    if (!used || used >= size) return used ? ERROR_FILENAME_EXCED_RANGE : GetLastError();
    long_name.resize(used);
    while (long_name.size() > 3 && long_name.back() == L'\\') long_name.pop_back();
    if (CompareStringOrdinal(long_name.c_str(), -1, canonical.c_str(), -1, TRUE) != CSTR_EQUAL)
      return ERROR_CANT_ACCESS_FILE;
  }
  *result = std::move(opened);
  return 0;
}
DWORD Parent(const std::wstring &path, File *parent, std::wstring *leaf) {
  auto absolute = Absolute(path);
  auto slash = absolute.find_last_of(L'\\');
  if (slash == absolute.npos || slash + 1 == absolute.size())
    return ERROR_INVALID_NAME;
  *leaf = absolute.substr(slash + 1);
  auto directory = absolute.substr(0, slash + 1);
  return Checked(directory, FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                 parent);
}
bool Under(std::wstring_view path, std::wstring_view root) {
  return !root.empty() && path.size() >= root.size() &&
         (path.size() == root.size() || root.back() == L'\\' ||
          path[root.size()] == L'\\') &&
         CompareStringOrdinal(path.data(), static_cast<int>(root.size()),
                              root.data(), static_cast<int>(root.size()),
                              TRUE) == CSTR_EQUAL;
}
bool PcBlocked(const std::wstring &path, const std::wstring &data,
               const std::wstring &runtime, const std::wstring &user) {
  if (Under(path, data) || Under(path, runtime))
    return true;
  std::vector<std::wstring> parts;
  for (size_t start = 3; start < path.size();) {
    auto slash = path.find(L'\\', start);
    parts.push_back(path.substr(start, slash == path.npos ? path.size() - start
                                                          : slash - start));
    if (slash == path.npos)
      break;
    start = slash + 1;
  }
  const auto same = [](std::wstring_view a, std::wstring_view b) {
    return a.size() == b.size() &&
           CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(),
                                static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
  };
  if (parts.empty())
    return false;
  for (auto blocked :
       {L"Windows", L"Program Files", L"Program Files (x86)", L"ProgramData",
        L"Recovery", L"$Recycle.Bin", L"System Volume Information", L"Boot",
        L"EFI", L"PerfLogs", L"MSOCache"})
    if (same(parts[0], blocked))
      return true;
  if (parts.size() == 1)
    for (auto blocked : {L"pagefile.sys", L"hiberfil.sys", L"swapfile.sys",
                         L"bootmgr", L"BOOTNXT", L"bootmgr.efi"})
      if (same(parts[0], blocked))
        return true;
  std::wstring_view entry;
  if (Under(path, user) && path.size() > user.size()) {
    auto relative = std::wstring_view(path).substr(user.size() + 1);
    entry = relative.substr(0, relative.find(L'\\'));
  } else if (parts.size() >= 3 && same(parts[0], L"Users"))
    entry = parts[2];
  if (!entry.empty()) {
    for (auto blocked : {L"AppData", L".ssh", L".gnupg", L".aws", L".kube",
                         L".azure", L".android", L".docker", L".config",
                         L".git-credentials", L".netrc", L"_netrc"})
      if (same(entry, blocked))
        return true;
    if (entry.size() >= 10 && same(entry.substr(0, 10), L"ntuser.dat"))
      return true;
  }
  return false;
}
DWORD PcRooted(const std::vector<std::wstring> &args, uint32_t flags,
               HANDLE *offered, std::vector<std::wstring> *out) {
  namespace wire = gesher::rooted_storage_wire;
  namespace policy = gesher::shared_storage_policy;
  if (args.size() != 9 || flags)
    return ERROR_INVALID_PARAMETER;
  const auto number = [](const std::wstring &value, uint32_t *result) {
    wchar_t *end = nullptr;
    unsigned long long parsed = wcstoull(value.c_str(), &end, 10);
    if (value.empty() || !end || *end || parsed > UINT32_MAX)
      return false;
    *result = static_cast<uint32_t>(parsed);
    return true;
  };
  uint32_t op = 0, bits = 0, mode_value = 0, mask = 0, drives = 0;
  if (!number(args[2], &op) || !number(args[3], &bits) ||
      !number(args[4], &mode_value) ||
      mode_value > static_cast<uint32_t>(policy::StorageMode::kManager) ||
      !number(args[5], &mask) || mask > 7 || !number(args[6], &drives) ||
      (drives & ~0x3ffffffu))
    return ERROR_INVALID_PARAMETER;
  HANDLE raw_token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token))
    return GetLastError();
  File token(raw_token);
  DWORD chars = 0;
  GetUserProfileDirectoryW(raw_token, nullptr, &chars);
  if (!chars || chars > 32768)
    return ERROR_INVALID_DATA;
  std::wstring user(chars, L'\0');
  if (!GetUserProfileDirectoryW(raw_token, user.data(), &chars))
    return GetLastError();
  user.resize(wcslen(user.c_str()));
  user = Absolute(user);
  const auto mode = static_cast<policy::StorageMode>(mode_value);
  auto source = Absolute(args[0]),
       target = args[1].empty() ? std::wstring{} : Absolute(args[1]);
  const bool metadata =
      op == static_cast<uint32_t>(wire::Op::kOpen) &&
      (bits & wire::kAccessMask) == wire::kMetadata &&
      !(bits & (wire::kCreate | wire::kTruncate | wire::kDeleteOnClose));
  const bool writes =
      op != static_cast<uint32_t>(wire::Op::kOpen) ||
      (bits & wire::kAccessMask) == wire::kWrite ||
      (bits & wire::kAccessMask) == wire::kReadWrite ||
      (bits & wire::kAccessMask) == wire::kMetadataWrite ||
      (bits & (wire::kCreate | wire::kTruncate | wire::kDeleteOnClose));
  const auto permitted = [&](const std::wstring &path) {
    if (path.size() < 3 || path[1] != L':' || path[2] != L'\\' ||
        PcBlocked(path, Absolute(args[7]), Absolute(args[8]), user))
      return false;
    wchar_t drive = path[0] >= L'a' && path[0] <= L'z' ? path[0] - 32 : path[0];
    const bool selected =
        drive >= L'A' && drive <= L'Z' && (drives & (1u << (drive - L'A')));
    if (!Under(path, user) && !selected)
      return false;
    if (writes)
      return mode == policy::StorageMode::kManager ||
             mode == policy::StorageMode::kLegacyRw;
    if (mode == policy::StorageMode::kScoped)
      return metadata && (path == user || (selected && path.size() == 3));
    return true;
  };
  if (!permitted(source) ||
      (op == static_cast<uint32_t>(wire::Op::kRename) && !permitted(target)))
    return ERROR_ACCESS_DENIED;
  // Expand/verify the actual object before any destructive open. In
  // particular, an 8.3 alias must not turn an allowed spelling into AppData,
  // credentials, the runtime, or an unselected volume behind the policy.
  File checked_source(
      CreateFileW(source.c_str(), FILE_READ_ATTRIBUTES,
                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                  nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  DWORD existing = checked_source.get() == INVALID_HANDLE_VALUE ? GetLastError()
                                                                : ERROR_SUCCESS;
  const bool may_create =
      op == static_cast<uint32_t>(wire::Op::kMakeDirectory) ||
      (op == static_cast<uint32_t>(wire::Op::kOpen) && (bits & wire::kCreate));
  if (existing && !(may_create && (existing == ERROR_FILE_NOT_FOUND ||
                                   existing == ERROR_PATH_NOT_FOUND)))
    return existing;
  const auto resolved_parent = [&](const std::wstring &path,
                                   std::wstring *resolved) -> DWORD {
    const auto slash = path.find_last_of(L'\\');
    if (slash == path.npos || slash + 1 == path.size())
      return ERROR_INVALID_NAME;
    File parent(CreateFileW(
        path.substr(0, slash + 1).c_str(),
        FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (parent.get() == INVALID_HANDLE_VALUE)
      return GetLastError();
    auto canonical = Canonical(parent.get());
    if (canonical.empty())
      return ERROR_CANT_ACCESS_FILE;
    *resolved = canonical + (canonical.back() == L'\\' ? L"" : L"\\") +
                path.substr(slash + 1);
    return ERROR_SUCCESS;
  };
  if (existing) {
    DWORD checked = resolved_parent(source, &source);
    if (checked)
      return checked;
  } else {
    const DWORD attributes = GetFileAttributesW(source.c_str());
    if (op != static_cast<uint32_t>(wire::Op::kOpen) &&
        attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
      return ERROR_CANT_ACCESS_FILE;
    source = Canonical(checked_source.get());
    if (source.empty())
      return ERROR_CANT_ACCESS_FILE;
  }
  if (op == static_cast<uint32_t>(wire::Op::kRename)) {
    DWORD checked = resolved_parent(target, &target);
    if (checked)
      return checked;
  }
  // Junctions/short names are judged by the actual target. Mutating walks then
  // use its canonical spelling and the existing pinned no-reparse backend.
  if (!permitted(source) ||
      (op == static_cast<uint32_t>(wire::Op::kRename) && !permitted(target)))
    return ERROR_ACCESS_DENIED;
  File source_root;
  DWORD error =
      Checked(source.substr(0, 3),
              FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, &source_root);
  if (error)
    return error;
  rooted::Roots roots{source_root.get(), INVALID_HANDLE_VALUE};
  auto relative = source.substr(3);
  std::replace(relative.begin(), relative.end(), L'\\', L'/');
  if (op == static_cast<uint32_t>(wire::Op::kOpen)) {
    if (bits & ~wire::kOpenFlags)
      return ERROR_INVALID_PARAMETER;
    rooted::OpenRequest request;
    switch (bits & wire::kAccessMask) {
    case wire::kRead:
      request.access = rooted::Access::kRead;
      break;
    case wire::kWrite:
      request.access = rooted::Access::kWrite;
      break;
    case wire::kReadWrite:
      request.access = rooted::Access::kReadWrite;
      break;
    case wire::kMetadata:
      request.access = rooted::Access::kMetadata;
      break;
    case wire::kMetadataWrite:
      request.access = rooted::Access::kMetadataWrite;
      break;
    default:
      return ERROR_INVALID_PARAMETER;
    }
    request.create = bits & wire::kCreate;
    request.exclusive = bits & wire::kExclusive;
    request.truncate = bits & wire::kTruncate;
    request.directory = bits & wire::kDirectory;
    request.read_only_create = bits & wire::kReadOnlyCreate;
    request.write_through = bits & wire::kWriteThrough;
    request.delete_on_close = bits & wire::kDeleteOnClose;
    request.overlapped = bits & wire::kOverlapped;
    if (bits & wire::kShareOverride)
      request.share_mode = (bits & wire::kShareMask) >> wire::kShareShift;
    bool created = false;
    HANDLE raw = INVALID_HANDLE_VALUE;
    error = Error(rooted::Open(roots, rooted::Area::kCredential, relative,
                               request, &raw, &created));
    if (error)
      return error;
    File actual(raw);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(raw, &info))
      return GetLastError();
    if (mode == policy::StorageMode::kMediaRo &&
        !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
        !policy::HasMediaExtension(source, mask))
      return ERROR_ACCESS_DENIED;
    *offered = actual.release();
    out->push_back(created ? L"1" : L"0");
    return 0;
  }
  if (op == static_cast<uint32_t>(wire::Op::kMakeDirectory) && !bits)
    return Error(
        rooted::MakeDirectory(roots, rooted::Area::kCredential, relative));
  if (op == static_cast<uint32_t>(wire::Op::kRemove) &&
      !(bits & ~wire::kDirectory))
    return Error(rooted::Remove(roots, rooted::Area::kCredential, relative,
                                bits & wire::kDirectory));
  if (op == static_cast<uint32_t>(wire::Op::kRename) &&
      !(bits & ~wire::kReplace)) {
    File target_root;
    error = Checked(target.substr(0, 3),
                    FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                    &target_root);
    if (error)
      return error;
    roots.device = target_root.get();
    auto to = target.substr(3);
    std::replace(to.begin(), to.end(), L'\\', L'/');
    return Error(rooted::RenameBetween(roots, rooted::Area::kCredential,
                                       relative, rooted::Area::kDevice, to,
                                       bits & wire::kReplace));
  }
  return ERROR_INVALID_PARAMETER;
}
DWORD Query(uint32_t operation, const std::vector<std::wstring> &args,
            uint32_t flags, HANDLE policy, HANDLE *offered,
            std::vector<std::wstring> *out) {
  const auto live = [&] {
    media::Policy query;
    query.check = media::Check::kLive;
    uint32_t answer = 0;
    const auto deadline = GetTickCount64() + 1500;
    return gesher::binder_bootstrap::Transfer(policy, &query, sizeof(query),
                                              true, deadline) &&
           gesher::binder_bootstrap::Transfer(policy, &answer, sizeof(answer),
                                              false, deadline) &&
           answer == 1;
  };
  if (!live())
    return ERROR_CANCELLED;
  if (operation == fs::kLocationStatus || operation == fs::kLocationFix)
    return gesher::desktop_location::Query(operation == fs::kLocationFix, args,
                                            flags, live, out);
  if (operation == fs::kPcRooted)
    return PcRooted(args, flags, offered, out);
  if (operation == fs::kOpenUrl || operation == fs::kUrlHandler) {
    if (args.size() != 1 || flags)
      return ERROR_INVALID_PARAMETER;
    bool available = false;
    if (operation == fs::kOpenUrl) {
      const auto colon = args[0].find(L':');
      auto scheme = args[0].substr(0, colon);
      std::transform(
          scheme.begin(), scheme.end(), scheme.begin(),
          [](wchar_t c) { return c >= L'A' && c <= L'Z' ? c + 32 : c; });
      if (colon == args[0].npos ||
          args[0].find_first_of(L"\r\n") != args[0].npos ||
          (args[0] != L"ms-settings:privacy-location" &&
           scheme != L"http" && scheme != L"https" && scheme != L"mailto" &&
           scheme != L"tel" && scheme != L"sms" && scheme != L"geo"))
        return ERROR_INVALID_PARAMETER;
      available = gesher::devsvc::OpenUrl(U16(args[0]));
    } else
      available = dev::QueryUrlHandler(args[0].c_str(), nullptr) ==
                  dev::UrlHandler::kRegistered;
    out->push_back(available ? L"1" : L"0");
    return ERROR_SUCCESS;
  }
  if (operation == fs::kPick) {
    if (args.size() != 6 || (flags & ~0x3ffu) || (flags & 255u) > 2)
      return ERROR_INVALID_PARAMETER;
    auto active = [](void *value) {
      return (*static_cast<decltype(live) *>(value))();
    };
    wchar_t *end = nullptr;
    auto pid = wcstoul(args[5].c_str(), &end, 10);
    if (!end || *end)
      return ERROR_INVALID_PARAMETER;
    auto selection = gesher::devsvc::PickDocuments(
        flags & 255u, U16(args[0]), U16(args[1]), U16(args[2]), U16(args[3]),
        U16(args[4]), (flags & 256u) != 0, (flags & 512u) != 0, pid, active,
        const_cast<void *>(static_cast<const void *>(&live)));
    if (selection.error)
      return HRESULT_CODE(selection.error);
    for (const auto &path : selection.paths)
      out->emplace_back(path.begin(), path.end());
    return 0;
  }
  if (operation == fs::kFrame) {
    if (args.size() != 5 || flags)
      return ERROR_INVALID_PARAMETER;
    auto active = [](void *value) {
      return (*static_cast<decltype(live) *>(value))();
    };
    auto framed = gesher::devsvc::FrameCameraImage(
        U16(args[0]), U16(args[1]), _wtoi(args[2].c_str()),
        _wtoi(args[3].c_str()), wcstoul(args[4].c_str(), nullptr, 10), active,
        const_cast<void *>(static_cast<const void *>(&live)));
    *out = {framed.available ? L"1" : L"0", framed.confirmed ? L"1" : L"0",
            std::to_wstring(framed.scale), std::to_wstring(framed.offset_x),
            std::to_wstring(framed.offset_y)};
    return 0;
  }
  if (args.empty())
    return ERROR_INVALID_PARAMETER;
  if (operation == fs::kCreate || operation == fs::kMove ||
      operation == fs::kDelete) {
    File parent;
    std::wstring leaf;
    DWORD error = Parent(args[0], &parent, &leaf);
    if (error)
      return error;
    rooted::Roots roots{parent.get(), INVALID_HANDLE_VALUE};
    if (operation == fs::kCreate) {
      if (args.size() != 1 || flags > 1)
        return ERROR_INVALID_PARAMETER;
      if (flags)
        error = Error(
            rooted::MakeDirectory(roots, rooted::Area::kCredential, leaf));
      else {
        rooted::OpenRequest request;
        request.access = rooted::Access::kReadWrite;
        request.create = true;
        request.exclusive = true;
        HANDLE created = INVALID_HANDLE_VALUE;
        error = Error(rooted::Open(roots, rooted::Area::kCredential, leaf,
                                   request, &created));
        File cleanup(created);
      }
      if (!error)
        out->push_back(Absolute(args[0]));
      return error;
    }
    if (operation == fs::kDelete) {
      if (args.size() != 1 || flags)
        return ERROR_INVALID_PARAMETER;
      File source;
      error = Checked(args[0], FILE_READ_ATTRIBUTES, &source);
      if (error)
        return error;
      BY_HANDLE_FILE_INFORMATION info{};
      if (!GetFileInformationByHandle(source.get(), &info))
        return GetLastError();
      return Error(rooted::Remove(
          roots, rooted::Area::kCredential, leaf,
          (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0));
    }
    if (args.size() != 2 || flags)
      return ERROR_INVALID_PARAMETER;
    File target_parent;
    std::wstring target;
    error = Parent(args[1], &target_parent, &target);
    if (error)
      return error;
    roots.device = target_parent.get();
    error = Error(rooted::RenameBetween(roots, rooted::Area::kCredential, leaf,
                                        rooted::Area::kDevice, target, false));
    if (!error)
      out->push_back(Absolute(args[1]));
    return error;
  }
  File object;
  DWORD error = Checked(args[0],
                        operation == fs::kList
                            ? FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES
                            : FILE_READ_ATTRIBUTES,
                        &object);
  if (error)
    return error;
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(object.get(), &info))
    return GetLastError();
  const bool directory =
      (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  if (operation == fs::kStat) {
    if (args.size() != 1 || flags)
      return ERROR_INVALID_PARAMETER;
    ULARGE_INTEGER size{}, time{};
    size.HighPart = info.nFileSizeHigh;
    size.LowPart = info.nFileSizeLow;
    time.HighPart = info.ftLastWriteTime.dwHighDateTime;
    time.LowPart = info.ftLastWriteTime.dwLowDateTime;
    File readable(
        ReOpenFile(object.get(), directory ? FILE_LIST_DIRECTORY : GENERIC_READ,
                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                   FILE_FLAG_BACKUP_SEMANTICS));
    File writable(
        ReOpenFile(object.get(), directory ? FILE_ADD_FILE : GENERIC_WRITE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                   FILE_FLAG_BACKUP_SEMANTICS));
    *out = {
        Canonical(object.get()),
        directory ? L"directory" : L"file",
        std::to_wstring(size.QuadPart),
        std::to_wstring(time.QuadPart > 116444736000000000ULL
                            ? (time.QuadPart - 116444736000000000ULL) / 10000
                            : 0),
        readable.get() != INVALID_HANDLE_VALUE ? L"1" : L"0",
        writable.get() != INVALID_HANDLE_VALUE ? L"1" : L"0",
        gesher::devsvc::IsLocalDocument(U16(args[0])) ? L"1" : L"0",
        std::to_wstring(info.dwVolumeSerialNumber) + L":" +
            std::to_wstring(info.nFileIndexHigh) + L":" +
            std::to_wstring(info.nFileIndexLow)};
    return 0;
  }
  if (operation == fs::kSame) {
    if (args.size() != 2 || flags)
      return ERROR_INVALID_PARAMETER;
    File other;
    error = Checked(args[1], FILE_READ_ATTRIBUTES, &other);
    if (error)
      return error;
    BY_HANDLE_FILE_INFORMATION second{};
    if (!GetFileInformationByHandle(other.get(), &second))
      return GetLastError();
    out->push_back(info.dwVolumeSerialNumber == second.dwVolumeSerialNumber &&
                           info.nFileIndexHigh == second.nFileIndexHigh &&
                           info.nFileIndexLow == second.nFileIndexLow
                       ? L"1"
                       : L"0");
    return 0;
  }
  if (operation == fs::kList) {
    if (args.size() != 1 || flags || !directory)
      return ERROR_DIRECTORY;
    std::vector<BYTE> buffer(65536);
    bool first = true;
    const auto base = Canonical(object.get());
    for (;;) {
      if (!live())
        return ERROR_CANCELLED;
      if (!GetFileInformationByHandleEx(
              object.get(),
              first ? FileIdBothDirectoryRestartInfo : FileIdBothDirectoryInfo,
              buffer.data(), static_cast<DWORD>(buffer.size()))) {
        error = GetLastError();
        return error == ERROR_NO_MORE_FILES ? 0 : error;
      }
      first = false;
      for (auto *item =
               reinterpret_cast<FILE_ID_BOTH_DIR_INFO *>(buffer.data());
           ; item = reinterpret_cast<FILE_ID_BOTH_DIR_INFO *>(
                 reinterpret_cast<BYTE *>(item) + item->NextEntryOffset)) {
        std::wstring name(item->FileName,
                          item->FileNameLength / sizeof(wchar_t));
        if (name != L"." && name != L"..")
          out->push_back(base + (base.back() == L'\\' ? L"" : L"\\") + name);
        if (out->size() > 65536)
          return ERROR_NOT_ENOUGH_QUOTA;
        if (!item->NextEntryOffset)
          break;
      }
    }
  }
  if (operation == fs::kOpen) {
    if (args.size() != 1 || directory || (flags & ~0x3e000000u) ||
        (flags & 0x08000000u))
      return ERROR_INVALID_PARAMETER;
    if ((flags & 0x06000000u) && (flags & 0x30000000u) == 0x10000000u)
      return ERROR_INVALID_PARAMETER;
    DWORD access = 0;
    switch (flags & 0x30000000u) {
    case 0x10000000u:
      access = GENERIC_READ;
      break;
    case 0x20000000u:
      access = GENERIC_WRITE;
      break;
    case 0x30000000u:
      access = GENERIC_READ | GENERIC_WRITE;
      break;
    default:
      return ERROR_INVALID_PARAMETER;
    }
    if (flags & 0x02000000u) {
      access &= ~GENERIC_WRITE;
      access |= FILE_APPEND_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
    }
    File actual(
        ReOpenFile(object.get(), access,
                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0));
    if (actual.get() == INVALID_HANDLE_VALUE)
      return GetLastError();
    if (flags & 0x04000000u) {
      LARGE_INTEGER zero{};
      if (!(access & (GENERIC_WRITE | FILE_APPEND_DATA)) ||
          !SetFilePointerEx(actual.get(), zero, nullptr, FILE_BEGIN) ||
          !SetEndOfFile(actual.get()))
        return GetLastError();
    }
    *offered = actual.release();
    return 0;
  }
  return ERROR_INVALID_PARAMETER;
}
} // namespace
int wmain(int argc, wchar_t **argv) try {
  if (argc == 2 && std::wstring_view(argv[1]) == L"--desktop-locale") {
    const auto property = [](const char *key, const wchar_t *value) {
      std::printf("%s=", key);
      for (const wchar_t *at = value; *at; ++at) {
        if (*at >= 32 && *at <= 126 && *at != L'\\')
          std::putchar(static_cast<char>(*at));
        else
          std::printf("\\u%04x", static_cast<unsigned>(*at));
      }
      std::putchar('\n');
    };
    wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
    if (!GetUserDefaultLocaleName(name, LOCALE_NAME_MAX_LENGTH))
      return GetLastError();
    property("localeName", name);
    wchar_t *preferred = GesherPreferredLanguages();
    if (!preferred)
      return ERROR_NO_DATA;
    std::wstring languages;
    for (const wchar_t *at = preferred; *at; at += wcslen(at) + 1) {
      if (!languages.empty())
        languages += L',';
      languages += at;
    }
    HeapFree(GetProcessHeap(), 0, preferred);
    property("uiLanguages", languages.c_str());
    using Region = int(WINAPI *)(LPWSTR, int);
    const auto region = reinterpret_cast<Region>(GetProcAddress(
        GetModuleHandleW(L"kernel32.dll"), "GetUserDefaultGeoName"));
    wchar_t geo[85]{};
    if (region && region(geo, 85))
      property("homeRegion", geo);
    for (const auto type : {0x0du, 0x0eu, 0x0fu, 0x1fu, 0x20u, 0x1003u, 0x1009u,
                            0x100cu, 0x1014u, 0x79u})
      for (const auto modifier : {0u, 0x80000000u}) {
        const auto query = type | modifier;
        wchar_t value[4096]{};
        if (GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, query, value, 4096)) {
          const auto key = "info." + std::to_string(query);
          property(key.c_str(), value);
        }
      }
    return std::ferror(stdout) ? ERROR_WRITE_FAULT : ERROR_SUCCESS;
  }
  if (argc != 1)
    return ERROR_INVALID_PARAMETER;
  const HRESULT initialized = CoInitializeEx(
      nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  if (FAILED(initialized))
    return HRESULT_CODE(initialized);
  struct Com {
    ~Com() { CoUninitialize(); }
  } com;
  HANDLE data = GetStdHandle(STD_INPUT_HANDLE),
         policy = GetStdHandle(STD_OUTPUT_HANDLE);
  if (GetFileType(data) != FILE_TYPE_PIPE ||
      GetFileType(policy) != FILE_TYPE_PIPE)
    return ERROR_INVALID_HANDLE;
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (!SetNamedPipeHandleState(data, &mode, nullptr, nullptr) ||
      !SetNamedPipeHandleState(policy, &mode, nullptr, nullptr))
    return GetLastError();
  const auto transfer = [&](void *value, DWORD size, bool write) {
    return gesher::binder_bootstrap::Transfer(data, value, size, write,
                                              GetTickCount64() + 300000);
  };
  for (;;) {
    fs::Request request;
    if (!transfer(&request, sizeof(request), false))
      return 0;
    if (request.magic != fs::kMagic || request.version != fs::kVersion ||
        request.count > fs::kMaxArguments)
      return ERROR_INVALID_DATA;
    std::vector<std::wstring> args;
    size_t units = 0;
    for (uint32_t i = 0; i < request.count; ++i) {
      uint32_t count = 0;
      if (!transfer(&count, sizeof(count), false) || count > fs::kMaxUnits ||
          units + count > fs::kMaxUnits)
        return ERROR_INVALID_DATA;
      units += count;
      std::wstring value(count, L'\0');
      if (!transfer(value.data(), count * sizeof(wchar_t), false) ||
          value.find(L'\0') != value.npos)
        return ERROR_INVALID_DATA;
      args.push_back(std::move(value));
    }
    fs::Reply reply;
    HANDLE raw = nullptr;
    std::vector<std::wstring> values;
    reply.status =
        Query(request.operation, args, request.flags, policy, &raw, &values);
    File offered(raw);
    if (reply.status)
      values.clear();
    size_t output_units = 0;
    for (const auto &value : values)
      output_units += value.size();
    if (values.size() > fs::kMaxStrings || output_units > fs::kMaxReplyUnits) {
      reply.status = ERROR_BUFFER_OVERFLOW;
      values.clear();
    }
    reply.count = static_cast<uint32_t>(values.size());
    reply.file = reply.status ? 0 : reinterpret_cast<uintptr_t>(raw);
    if (!transfer(&reply, sizeof(reply), true))
      return ERROR_BROKEN_PIPE;
    for (auto &value : values) {
      uint32_t count = static_cast<uint32_t>(value.size());
      if (!transfer(&count, sizeof(count), true) ||
          !transfer(value.data(), count * sizeof(wchar_t), true))
        return ERROR_BROKEN_PIPE;
    }
    fs::Ack ack;
    if (!transfer(&ack, sizeof(ack), false) || ack.magic != fs::kMagic ||
        ack.version != fs::kVersion)
      return ERROR_BROKEN_PIPE;
  }
} catch (const std::bad_alloc &) {
  return ERROR_NOT_ENOUGH_MEMORY;
}
