// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <shlwapi.h>
#include <xmllite.h>
#include <string>
#include <cstdlib>
namespace gesher::usb_storage {
inline bool DriveRelativeDocumentUri(std::wstring_view uri) {
  constexpr std::wstring_view normal = L"content://com.gesher.documents/";
  constexpr std::wstring_view user = L"content://0@com.gesher.documents/";
  if (uri.starts_with(normal)) uri.remove_prefix(normal.size());
  else if (uri.starts_with(user)) uri.remove_prefix(user.size());
  else return false;
  const auto hex = [](wchar_t c) { return c >= L'0' && c <= L'9' ? c - L'0' : c >= L'a' && c <= L'f' ? c - L'a' + 10 : c >= L'A' && c <= L'F' ? c - L'A' + 10 : -1; };
  while (!uri.empty()) {
    const auto end = uri.find(L'/');
    const auto component = uri.substr(0, end);
    if (end == uri.npos) break;
    uri.remove_prefix(end + 1);
    if (component != L"tree" && component != L"document") continue;
    const auto encoded = uri.substr(0, uri.find_first_of(L"/?#"));
    std::wstring id;
    for (size_t i = 0; i < encoded.size(); ++i) {
      if (encoded[i] == L'%' && i + 2 < encoded.size() && hex(encoded[i + 1]) >= 0 && hex(encoded[i + 2]) >= 0) {
        id.push_back(static_cast<wchar_t>(hex(encoded[i + 1]) * 16 + hex(encoded[i + 2]))); i += 2;
      } else id.push_back(encoded[i]);
    }
    const bool drive = id.size() >= 6 && id.starts_with(L"/mnt/") &&
        ((id[5] >= L'a' && id[5] <= L'z') || (id[5] >= L'A' && id[5] <= L'Z')) &&
        (id.size() == 6 || id[6] == L'/');
    const bool unc = id.starts_with(L"/mnt/unc/");
    if (id.starts_with(L"/") && !drive && !unc) return true;
  }
  return false;
}
// Parse exactly UriGrants' persisted XML under the desktop user's access.
// Empty/unrelated grants do not require a drive mapping. External entities and
// DTDs cannot cause file/network access; oversized/malformed state fails closed.
inline DWORD LegacyDocumentsNeedDrive(const std::wstring& path, HANDLE desktop, bool* needed) {
  struct Stream { IStream* value = nullptr; ~Stream() { if (value) value->Release(); } } stream;
  if (desktop && !ImpersonateLoggedOnUser(desktop)) return GetLastError();
  HRESULT result = SHCreateStreamOnFileEx(path.c_str(), STGM_READ | STGM_SHARE_DENY_WRITE, FILE_ATTRIBUTE_NORMAL, FALSE, nullptr, &stream.value);
  if (desktop && !RevertToSelf()) std::abort();
  if (result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) || result == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)) return ERROR_SUCCESS;
  if (FAILED(result)) return static_cast<DWORD>(result);
  STATSTG stat{};
  result = stream.value->Stat(&stat, STATFLAG_NONAME);
  if (FAILED(result) || stat.cbSize.QuadPart > 16 * 1024 * 1024) return ERROR_INVALID_DATA;
  struct Reader { IXmlReader* value = nullptr; ~Reader() { if (value) value->Release(); } } reader;
  result = CreateXmlReader(__uuidof(IXmlReader), reinterpret_cast<void**>(&reader.value), nullptr);
  if (FAILED(result)) return static_cast<DWORD>(result);
  if (FAILED(reader.value->SetProperty(XmlReaderProperty_DtdProcessing, DtdProcessing_Prohibit)) ||
      FAILED(reader.value->SetProperty(XmlReaderProperty_MaxElementDepth, 16)) ||
      FAILED(reader.value->SetInput(stream.value))) return ERROR_INVALID_DATA;
  XmlNodeType type{};
  while ((result = reader.value->Read(&type)) == S_OK) {
    if (type != XmlNodeType_Element) continue;
    const wchar_t* name = nullptr; UINT chars = 0;
    if (FAILED(reader.value->GetLocalName(&name, &chars))) return ERROR_INVALID_DATA;
    if (std::wstring_view(name, chars) != L"uri-grant") continue;
    if (reader.value->MoveToAttributeByName(L"uri", nullptr) != S_OK) return ERROR_INVALID_DATA;
    const wchar_t* value = nullptr;
    if (FAILED(reader.value->GetValue(&value, &chars))) return ERROR_INVALID_DATA;
    if (DriveRelativeDocumentUri(std::wstring_view(value, chars))) *needed = true;
    reader.value->MoveToElement();
  }
  return result == S_FALSE ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}
}
