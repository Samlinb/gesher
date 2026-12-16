// Copyright (C) 2026 The Gesher Authors. All Rights Reserved.
//
// Real-NTFS selector and reparse-point checks for the protected data ancestor
// authority (compat/binder/data_ancestor.h). The production header is included
// unchanged and called with the real rooted_storage::Open; nothing is stubbed.
// It runs as an ordinary Windows process (no AppContainer, no Binder), so it
// covers which names the authority accepts and what it refuses to open; the
// AppContainer, broker identity and wire path are covered by
// installed-media-probe.cc and the installed private-data gate.
#include <windows.h>
#include <winioctl.h>

#include "../../compat/binder/data_ancestor.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {
namespace fs = std::filesystem;
namespace wire = gesher::rooted_storage_wire;

int checks = 0;
int failures = 0;

void Check(bool passed, const std::string& message) {
  ++checks;
  std::printf("%s %s\n", passed ? "ok  " : "FAIL", message.c_str());
  if (!passed) ++failures;
}

bool MakeDirectories(const fs::path& path) {
  std::error_code error;
  fs::create_directories(path, error);
  return !error;
}

// A directory junction (mount point) to an existing directory. The buffer
// layout is the documented IO_REPARSE_TAG_MOUNT_POINT one.
bool MakeJunction(const fs::path& link, const fs::path& target) {
  if (!MakeDirectories(link)) return false;
  const std::wstring substitute = L"\\??\\" + fs::absolute(target).wstring();
  const USHORT substitute_bytes = static_cast<USHORT>(substitute.size() * sizeof(wchar_t));
  const USHORT data_bytes = static_cast<USHORT>(8 + substitute_bytes + 2 + 2);
  std::vector<BYTE> buffer(8 + data_bytes, 0);
  auto put16 = [&](size_t at, USHORT value) { std::memcpy(&buffer[at], &value, sizeof(value)); };
  const ULONG tag = 0xA0000003;  // IO_REPARSE_TAG_MOUNT_POINT
  std::memcpy(&buffer[0], &tag, sizeof(tag));
  put16(4, data_bytes);
  put16(8, 0);                       // substitute name offset
  put16(10, substitute_bytes);       // substitute name length
  put16(12, substitute_bytes + 2);   // print name offset
  put16(14, 0);                      // print name length
  std::memcpy(&buffer[16], substitute.data(), substitute_bytes);
  const HANDLE handle = CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return false;
  DWORD returned = 0;
  const bool ok = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, buffer.data(),
      static_cast<DWORD>(buffer.size()), nullptr, 0, &returned, nullptr) != FALSE;
  CloseHandle(handle);
  return ok;
}

bool IsReparsePoint(const fs::path& path) {
  const DWORD attributes = GetFileAttributesW(path.c_str());
  return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

struct Identity {
  uint64_t index = 0;
  uint32_t volume = 0;
  uint32_t links = 0;
  int64_t modified = 0;
  bool ok = false;
};

// Independent ground truth for a real directory: opened without following a
// reparse point, outside the code under test.
Identity Truth(const fs::path& path) {
  Identity identity;
  const HANDLE handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return identity;
  BY_HANDLE_FILE_INFORMATION info{};
  FILE_BASIC_INFO basic{};
  if (GetFileInformationByHandle(handle, &info) &&
      GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic))) {
    identity = {(uint64_t{info.nFileIndexHigh} << 32) | info.nFileIndexLow, info.dwVolumeSerialNumber,
        info.nNumberOfLinks, basic.LastWriteTime.QuadPart, true};
  }
  CloseHandle(handle);
  return identity;
}

int Query(const fs::path& trusted_root, const fs::path& requested, wire::DataAncestor* result) {
  *result = {};
  return gesher::data_ancestor::Query(trusted_root.c_str(), requested.wstring(), result);
}

bool Accepts(const fs::path& root, const fs::path& requested) {
  wire::DataAncestor result{};
  return Query(root, requested, &result) == 0;
}

// Refused, with no metadata published.
bool Refuses(const fs::path& root, const std::wstring& requested) {
  wire::DataAncestor result{};
  const int error = gesher::data_ancestor::Query(root.c_str(), requested, &result);
  return error != 0 && result.inode == 0 && result.volume == 0 && result.links == 0;
}

void AcceptedSelectors(const fs::path& base) {
  const fs::path root = base / L"selectors";
  MakeDirectories(root / L"data" / L"pkg");
  MakeDirectories(root / L"user_de" / L"0");
  MakeDirectories(root / L"user_de" / L"1");
  MakeDirectories(root / L"data2");
  MakeDirectories(root / L"datax");
  // Existing partial-prefix directories must still be denied by selection,
  // rather than merely failing later because they do not exist.
  MakeDirectories(root / L"dat");
  MakeDirectories(base / L"sel");
  Check(!IsReparsePoint(root) && !IsReparsePoint(root / L"data"), "control tree contains no reparse point");

  // Exact selectors: the broker's own location, its parents, the two fixed
  // parents under it, and nothing else. Identity comes from the directory itself.
  for (const fs::path& requested : {base, root, root / L"data", root / L"user_de", root / L"user_de" / L"0"}) {
    wire::DataAncestor result{};
    const Identity truth = Truth(requested);
    const int error = Query(root, requested, &result);
    Check(error == 0 && truth.ok && result.inode == truth.index && result.volume == truth.volume &&
          result.links == truth.links && std::llabs(result.modified - truth.modified) < 20000000,
        "accepted selector reports the real directory: " + requested.generic_string());
  }
  Check(Truth(root / L"data").ok && Truth(root / L"user_de").ok &&
          Truth(root / L"data").index != Truth(root / L"user_de").index,
      "different selectors are different directories");

  // The same selector written with a lower-case drive letter or the \\?\ prefix.
  std::wstring lower = (root / L"data").wstring();
  lower[0] = static_cast<wchar_t>(lower[0] | 0x20);
  Check(Accepts(root, lower), "drive letter case is not significant");
  Check(Accepts(L"\\\\?\\" + root.wstring(), root / L"data"), "extended-length trusted root is accepted");
}

void RefusedSelectors(const fs::path& base) {
  const fs::path root = base / L"selectors";
  const std::wstring data = (root / L"data").wstring();
  const std::wstring user = (root / L"user_de").wstring();
  Check(Refuses(root, data + L"\\pkg"), "child of the data selector is refused");
  Check(Refuses(root, user + L"\\0\\x"), "child of the device selector is refused");
  Check(Refuses(root, user + L"\\1"), "sibling of the device selector is refused");
  Check(Refuses(root, (root / L"data2").wstring()), "real sibling that shares the data prefix is refused");
  Check(Refuses(root, (root / L"datax").wstring()), "partial-component sibling is refused");
  Check(Refuses(root, data.substr(0, data.size() - 1)), "existing partial final component is refused");
  Check(Refuses(root, (base / L"sel").wstring()), "existing partial trusted-root component is refused");
  Check(Refuses(root, (root / L"Data").wstring()), "wrong-case component is refused");
  Check(Refuses(root, data + L"\\"), "trailing separator is refused");
  Check(Refuses(root, data + L"\\.."), "parent traversal is refused");
  Check(Refuses(root, user + L"\\0\\..\\..\\data"), "traversal back into another selector is refused");
  Check(Refuses(root, data + L"/pkg"), "forward-slash separator is refused");
  Check(Refuses(root, std::wstring(L"C:\\")), "drive root is refused");
  Check(Refuses(root, L""), "empty name is refused");
  Check(Refuses(root, L"\\\\server\\share\\data"), "UNC name is refused");
  Check(Refuses(root, L"\\\\?\\" + data), "extended-length request is refused");
  Check(Refuses(root, std::wstring(data.data(), data.size()) + std::wstring(1, L'\0') + L"x"),
      "embedded NUL is refused");
  Check(Refuses(root, std::wstring(5000, L'a')), "over-long name is refused");
  Check(Refuses(L"", data) && Refuses(L"C:\\", data) && Refuses(L"relative\\root", data),
      "empty, drive-only and relative trusted roots are refused");
}

void ReparsePoints(const fs::path& base) {
  // Leaf: the selector itself is a junction to a real directory.
  const fs::path leaf = base / L"leaf";
  MakeDirectories(base / L"leaf-target");
  MakeDirectories(leaf / L"user_de" / L"0");
  const bool leaf_made = MakeJunction(leaf / L"data", base / L"leaf-target");
  Check(leaf_made && IsReparsePoint(leaf / L"data"), "created a leaf junction for the data selector");
  Check(Refuses(leaf, (leaf / L"data").wstring()), "a reparse point at the selector leaf is refused");
  Check(Accepts(leaf, leaf / L"user_de" / L"0"), "the real selectors beside the junction are still served");

  // Middle: an intermediate component of the selector is a junction.
  const fs::path middle = base / L"middle";
  MakeDirectories(base / L"middle-target" / L"0");
  MakeDirectories(middle / L"data");
  const bool middle_made = MakeJunction(middle / L"user_de", base / L"middle-target");
  Check(middle_made && IsReparsePoint(middle / L"user_de"), "created a middle junction for the device selector");
  Check(Refuses(middle, (middle / L"user_de" / L"0").wstring()),
      "a reparse point in the middle of the selector is refused");
  Check(Refuses(middle, (middle / L"user_de").wstring()), "a reparse-point parent selector is refused");
  Check(Accepts(middle, middle / L"data"), "the real data selector beside the junction is still served");

  // Sibling: a junction next to the selectors that points at one is never a selector.
  const fs::path sibling = base / L"sibling";
  MakeDirectories(sibling / L"data");
  MakeDirectories(sibling / L"user_de" / L"0");
  const bool sibling_made = MakeJunction(sibling / L"data-link", sibling / L"data");
  Check(sibling_made && IsReparsePoint(sibling / L"data-link"), "created a sibling junction to the data selector");
  Check(Refuses(sibling, (sibling / L"data-link").wstring()), "a junction sibling is not a selector");
  Check(Accepts(sibling, sibling / L"data"), "the real data selector is unaffected by its junction sibling");

  // Above the trusted root: the root is reached through a junction.
  MakeDirectories(base / L"real-root" / L"data");
  MakeDirectories(base / L"real-root" / L"user_de" / L"0");
  const bool up_made = MakeJunction(base / L"up", base / L"real-root");
  Check(up_made && IsReparsePoint(base / L"up"), "created a junction above the trusted root");
  Check(Refuses(base / L"up", (base / L"up" / L"data").wstring()),
      "a reparse point above the selector is refused");
  Check(Accepts(base / L"real-root", base / L"real-root" / L"data"),
      "the same directories reached without the junction are served");

  // A symbolic link needs a privilege or Developer Mode; the junction cases
  // above already run unprivileged. Report which way it went.
  const fs::path symbolic = base / L"symbolic";
  MakeDirectories(symbolic / L"user_de" / L"0");
  MakeDirectories(base / L"symbolic-target");
  if (CreateSymbolicLinkW((symbolic / L"data").c_str(), (base / L"symbolic-target").c_str(),
          SYMBOLIC_LINK_FLAG_DIRECTORY | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
    Check(Refuses(symbolic, (symbolic / L"data").wstring()), "a symbolic link at the selector leaf is refused");
  } else {
    std::printf("info symbolic link cases not run: CreateSymbolicLinkW failed with %lu\n", GetLastError());
  }
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc != 2) {
    std::puts("Usage: data_ancestor_selector_probe <scratch parent>");
    return 2;
  }
  const fs::path base = fs::absolute(argv[1]) /
      (L"data-ancestor-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
  if (!MakeDirectories(base)) {
    std::puts("FAIL cannot create the scratch directory");
    return 1;
  }
  AcceptedSelectors(base);
  RefusedSelectors(base);
  ReparsePoints(base);
  std::error_code ignored;
  fs::remove_all(base, ignored);
  if (failures != 0) {
    std::printf("data ancestor selectors: %d of %d checks FAILED\n", failures, checks);
    return 1;
  }
  std::printf("data ancestor selectors and reparse points: all %d checks passed\n", checks);
  return 0;
}
