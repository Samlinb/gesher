// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#include "compiler_admission.h"
#include <algorithm>
#include <cwctype>
#include <map>
#include <set>
#include <string_view>
namespace gesher::usb_storage {
namespace {
struct Invalid {};
void Require(bool value) { if (!value) throw Invalid{}; }
std::wstring Lower(std::wstring value) { for (auto& c : value) c = static_cast<wchar_t>(towlower(c)); return value; }
bool Beneath(const std::wstring& child, const std::wstring& parent) { return child.size() > parent.size() && child.starts_with(parent) && child[parent.size()] == L'\\'; }
std::wstring Parent(const std::wstring& path) { const auto slash = path.rfind(L'\\'); Require(slash != path.npos); return path.substr(0, slash); }
std::wstring Leaf(const std::wstring& path) { return path.substr(path.rfind(L'\\') + 1); }
struct Planner {
  std::wstring runtime, data, base, code, reference, system_view;
  CompilerAdmission plan;
  std::wstring Path(std::wstring value) const {
    Require(!value.empty() && value.size() <= 32768 && value.find(L'\0') == value.npos);
    if (value.starts_with(L"/mnt/") && value.size() > 7 && iswalpha(value[5]) && value[6] == L'/') value = std::wstring(1, value[5]) + L":" + value.substr(6);
    else if (value.starts_with(L"/") && !value.starts_with(L"//")) {
      // Same-drive Unix paths are the runtime drive's real absolute paths,
      // matching DrivePath and Zygote.windowsPath; there are no guessed aliases.
      Require(runtime.size() >= 2); value = runtime.substr(0, 2) + value;
    }
    std::replace(value.begin(), value.end(), L'/', L'\\'); value = Lower(value);
    Require(value.size() > 3 && iswalpha(value[0]) && value[1] == L':' && value[2] == L'\\');
    for (size_t at = 3; at < value.size();) {
      const auto end = value.find(L'\\', at); const auto part = value.substr(at, end == value.npos ? value.size() - at : end - at);
      Require(!part.empty() && part != L"." && part != L".." && part.back() != L'.' && part.back() != L' ' && part.find_first_of(L":*?<>|\"") == part.npos);
      if (end == value.npos) break; at = end + 1; Require(at < value.size());
    }
    return value;
  }
  void Read(const std::wstring& path) {
    if (std::find(plan.read_only_files.begin(), plan.read_only_files.end(), path) == plan.read_only_files.end()) { Require(plan.read_only_files.size() < 256); plan.read_only_files.push_back(path); }
  }
  void Write(const std::wstring& path) {
    if (std::find(plan.writable_directories.begin(), plan.writable_directories.end(), path) == plan.writable_directories.end()) plan.writable_directories.push_back(path);
  }
  bool Profile(const std::wstring& path) const {
    const auto leaf = Leaf(path);
    return Parent(path) == reference && (leaf == L"primary.prof" || leaf == L"primary.prof.cloud" ||
        ((leaf.starts_with(L"primary-") || leaf.starts_with(L"current-")) && leaf.ends_with(L".prof") &&
         std::all_of(leaf.begin(), leaf.end(), [](wchar_t c) { return iswalnum(c) || c == L'-' || c == L'.'; })));
  }
  void Context(std::wstring_view text, size_t* cursor, unsigned depth) {
    Require(depth <= 32 && text.substr(*cursor).starts_with(L"PCL[")); *cursor += 4;
    const size_t end = text.find(L']', *cursor); Require(end != text.npos);
    const auto name = text.substr(*cursor, end - *cursor);
    if (!name.empty()) {
      auto path = Path(std::wstring(name));
      Require(((Beneath(path, runtime) || (!system_view.empty() && Beneath(path, system_view))) && (path.ends_with(L".jar") || path.ends_with(L".apk"))) ||
          (Beneath(path, data + L"\\app") && path.ends_with(L".apk")));
      Read(path);
    }
    *cursor = end + 1;
    if (*cursor < text.size() && text[*cursor] == L'{') {
      ++*cursor;
      for (;;) {
        if (*cursor < text.size() && text[*cursor] == L'~') ++*cursor;
        Context(text, cursor, depth + 1); Require(*cursor < text.size());
        const auto separator = text[(*cursor)++]; if (separator == L'}') break; Require(separator == L'#');
      }
    }
  }
};
bool Word(std::wstring_view value) { return !value.empty() && value.size() <= 64 && std::all_of(value.begin(), value.end(), [](wchar_t c) { return (c >= L'a' && c <= L'z') || c == L'-'; }); }
}
DWORD AdmitCompiler(const std::wstring& runtime, const std::wstring& data, const std::wstring& package,
    const std::wstring& base_apk, const std::wstring& tool, const std::vector<std::wstring>& arguments,
    CompilerAdmission* result, const std::wstring& system_view) try {
  Require(result && result->read_only_files.empty() && result->writable_directories.empty() && !package.empty() && package.size() <= 255 && arguments.size() <= 128);
  Require(package.front() != L'.' && package.back() != L'.' && std::all_of(package.begin(), package.end(), [](wchar_t c) { return iswalnum(c) || c == L'_' || c == L'.'; }));
  Planner p; p.runtime = p.Path(runtime); p.data = p.Path(data); p.base = p.Path(base_apk); p.code = Parent(p.base);
  Require(Beneath(p.base, p.data + L"\\app") && Leaf(p.base) == L"base.apk");
  if (!system_view.empty()) p.system_view = p.Path(system_view);
  p.reference = p.data + L"\\misc\\profiles\\ref\\" + Lower(package); p.Read(p.base);
  std::map<std::wstring, std::wstring> values; unsigned runtime_args = 0;
  for (size_t i = 0; i < arguments.size(); ++i) {
    const auto& argument = arguments[i]; Require(!argument.empty() && argument.size() <= 32768 && argument.find(L'\0') == argument.npos);
    if (argument == L"--runtime-arg") {
      Require(tool == L"dex2oat" && ++i < arguments.size()); const auto& option = arguments[i]; ++runtime_args;
      if (option.starts_with(L"-Xbootclasspath:")) {
        std::wstring_view paths(option); paths.remove_prefix(16); Require(!paths.empty());
        while (!paths.empty()) { const auto colon = paths.find(L':'); auto path = p.Path(std::wstring(paths.substr(0, colon))); Require(Beneath(path, p.runtime) && path.ends_with(L".jar")); p.Read(path); if (colon == paths.npos) break; paths.remove_prefix(colon + 1); Require(!paths.empty()); }
      } else Require(option == L"-Xms64m" || option == L"-Xmx512m" || option == L"-XX:LargeObjectSpace=map");
      continue;
    }
    const auto equal = argument.find(L'='); const auto key = argument.substr(0, equal);
    Require(values.emplace(key, equal == argument.npos ? L"" : argument.substr(equal + 1)).second);
  }
  auto take = [&](const wchar_t* key, bool required = true) { const auto found = values.find(key); if (found == values.end()) { Require(!required); return std::wstring{}; } auto value = found->second; values.erase(found); return value; };
  auto path_is_base = [&](const wchar_t* key) { Require(p.Path(take(key)) == p.base); };
  if (tool == L"dex2oat") {
    path_is_base(L"--dex-file"); path_is_base(L"--dex-location");
    const auto output = p.Path(take(L"--oat-file")); Require(output == p.code + L"\\oat.new\\x86_64\\base.odex"); p.Write(Parent(output));
    Require(take(L"--instruction-set") == L"x86_64" && Word(take(L"--compiler-filter")) && Word(take(L"--compilation-reason")));
    const auto context = take(L"--class-loader-context"); size_t cursor = 0; p.Context(context, &cursor, 0); Require(cursor == context.size());
    const auto image = take(L"--boot-image"); const auto colon = image.find(L':'); auto primary = p.Path(image.substr(0, colon)); Require(Beneath(primary, p.runtime) && primary.ends_with(L".art"));
    // --boot-image is an ART location, not a Windows file name. ART's
    // GetSystemImageFilename inserts the ISA directory before opening it;
    // the installed boot-image supplier has the same physical layout.
    p.Read(Parent(primary) + L"\\x86_64\\" + Leaf(primary));
    if (colon != image.npos) Require(image.substr(colon + 1) == image.substr(0, image.rfind(L'/', colon) + 1) + L"*");
    Require(runtime_args == 4);
    const auto profile = take(L"--profile-file", false); if (!profile.empty()) { auto path = p.Path(profile); Require(p.Profile(path)); p.Read(path); }
    const auto app_image = take(L"--app-image-file", false); if (!app_image.empty()) { Require(p.Path(app_image) == p.code + L"\\oat.new\\x86_64\\base.art"); Require(take(L"--image-format") == L"lz4"); }
    Require(take(L"--no-watch-dog").empty());
    const auto jobs = values.find(L"-j4"); if (jobs != values.end()) { Require(jobs->second.empty()); values.erase(jobs); } else Require(take(L"-j1").empty());
  } else {
    Require(tool == L"profman" && runtime_args == 0); path_is_base(L"--apk"); path_is_base(L"--dex-location");
    const auto input = p.Path(take(L"--profile-file")); Require(input == p.code + L"\\base.dm" || p.Profile(input)); p.Read(input);
    const auto output = p.Path(take(L"--reference-profile-file")); Require(p.Profile(output) && output != p.reference + L"\\primary.prof"); p.Write(p.reference);
    if (values.contains(L"--copy-and-update-profile-key")) Require(take(L"--copy-and-update-profile-key").empty() && input == p.code + L"\\base.dm");
    else Require(take(L"--force-merge-and-analyze").empty() && Parent(input) == p.reference);
  }
  Require(values.empty()); *result = std::move(p.plan); return ERROR_SUCCESS;
} catch (const Invalid&) { return ERROR_INVALID_PARAMETER; }
  catch (...) { return ERROR_NOT_ENOUGH_MEMORY; }
}
