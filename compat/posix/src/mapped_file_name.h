// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <psapi.h>
#include <cstdint>
#include <string>
#include <vector>

namespace gesher {
inline std::wstring MappedNtFileName(void* address) {
  wchar_t path[MAX_PATH * 4];
  // A nonzero prefix can still carry ERROR_MORE_DATA. Clear earlier errors
  // so only this call can select the real kernel-name fallback.
  SetLastError(ERROR_SUCCESS);
  const auto length=GetMappedFileNameW(GetCurrentProcess(),address,path,MAX_PATH * 4);
  const auto error=GetLastError();
  if(length&&length<MAX_PATH * 4&&error!=ERROR_MORE_DATA&&error!=ERROR_INSUFFICIENT_BUFFER)
    return std::wstring(path,length);
  if(!length&&error!=ERROR_MORE_DATA&&error!=ERROR_INSUFFICIENT_BUFFER)return {};
  // GetMappedFileNameW returned ERROR_MORE_DATA for an actual long NT path
  // despite a large caller buffer. Query that same real mapping directly;
  // never infer a pathname from its bytes or a remembered virtual address.
  using Query=LONG(NTAPI*)(HANDLE,void*,int,void*,SIZE_T,SIZE_T*);
  static const auto query=reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"),"NtQueryVirtualMemory"));
  if(!query)return {};
  std::vector<BYTE> storage(65568);SIZE_T returned=0;
  constexpr int mapped_filename_information=2;
  if(query(GetCurrentProcess(),address,mapped_filename_information,storage.data(),storage.size(),&returned)<0)return {};
  struct Name { USHORT length,maximum; wchar_t* value; };
  if(returned<sizeof(Name)||returned>storage.size())return {};
  const auto* name=reinterpret_cast<const Name*>(storage.data());
  const auto first=reinterpret_cast<uintptr_t>(storage.data()),text=reinterpret_cast<uintptr_t>(name->value);
  if(!name->length||name->length%sizeof(wchar_t)||name->length>name->maximum||
      text%alignof(wchar_t)||text<first+sizeof(Name)||text>first+returned||name->length>first+returned-text)return {};
  return std::wstring(name->value,name->length/sizeof(wchar_t));
}
}  // namespace gesher
