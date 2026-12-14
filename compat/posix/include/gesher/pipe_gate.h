// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <winternl.h>
#include <array>
#include <cstdint>
#include <string_view>
#include "ofd_shared.h"
namespace gesher::pipe_gate {
inline constexpr DWORD kRights=SYNCHRONIZE|MUTEX_MODIFY_STATE;
// A name is validation metadata only. Importers must receive the actual mutex
// capability: Local names resolve to different objects in distinct lowboxes.
inline bool Valid(HANDLE handle,const char (&marker)[33],bool reduced=true) {
  if(!marker[0])return handle==nullptr;
  if(!handle||handle==INVALID_HANDLE_VALUE||marker[32])return false;
  std::array<wchar_t,44> component{};constexpr wchar_t prefix[]=L"gesher-pipe-";
  constexpr size_t prefix_length=sizeof(prefix)/sizeof(wchar_t)-1;
  for(size_t i=0;i<prefix_length;++i)component[i]=prefix[i];
  for(size_t i=0;i<32;++i){const char digit=marker[i];
    if(!((digit>='0'&&digit<='9')||(digit>='a'&&digit<='f')))return false;
    component[prefix_length+i]=static_cast<wchar_t>(digit);}
  using Query=LONG(NTAPI*)(HANDLE,ULONG,void*,ULONG,ULONG*);
  const auto query=reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"),"NtQueryObject"));
  if(!query)return false;
  PUBLIC_OBJECT_BASIC_INFORMATION basic{};
  if(query(handle,0,&basic,sizeof(basic),nullptr)<0||(basic.GrantedAccess&kRights)!=kRights||
      (reduced&&basic.GrantedAccess!=kRights))return false;
  const auto text=[&](ULONG kind,std::wstring_view* result,auto& buffer){ULONG length=0;
    if(query(handle,kind,buffer.data(),static_cast<ULONG>(buffer.size()),&length)<0||
        length<sizeof(UNICODE_STRING)||length>buffer.size())return false;
    const auto* value=reinterpret_cast<const UNICODE_STRING*>(buffer.data());
    const uintptr_t base=reinterpret_cast<uintptr_t>(buffer.data()),start=reinterpret_cast<uintptr_t>(value->Buffer);
    if(!value->Buffer||!value->Length||(value->Length%sizeof(wchar_t))||value->Length>value->MaximumLength||
        start<base||start-base>length||value->Length>length-(start-base))return false;
    *result={value->Buffer,value->Length/sizeof(wchar_t)};return true;};
  alignas(UNICODE_STRING) std::array<BYTE,2048> type{},name{};
  std::wstring_view actual_type,actual_name;
  if(!text(2,&actual_type,type)||actual_type!=L"Mutant"||!text(1,&actual_name,name))return false;
  const auto slash=actual_name.find_last_of(L'\\');
  return slash!=std::wstring_view::npos&&actual_name.substr(slash+1)==std::wstring_view(component.data(),component.size());
}
inline DWORD Capture(HANDLE sender,HANDLE file,HANDLE shared,uint32_t kind,uint64_t value,HANDLE* captured) {
  if(!captured||*captured||value>INTPTR_MAX)return ERROR_INVALID_PARAMETER;
  if(!shared)return value?ERROR_INVALID_DATA:ERROR_SUCCESS;
  void* view=MapViewOfFile(shared,FILE_MAP_READ,0,0,sizeof(OfdShared));if(!view)return GetLastError();
  OfdShared header{};SIZE_T copied=0;
  const bool read=ReadProcessMemory(GetCurrentProcess(),view,&header,sizeof(header),&copied)&&copied==sizeof(header);
  UnmapViewOfFile(view);if(!read)return ERROR_INVALID_DATA;
  if(!header.pipe_gate[0])return value?ERROR_INVALID_DATA:ERROR_SUCCESS;
  if(!value||kind!=0||GetFileType(file)!=FILE_TYPE_PIPE)return ERROR_INVALID_DATA;
  HANDLE source=nullptr;
  if(!DuplicateHandle(sender,reinterpret_cast<HANDLE>(static_cast<uintptr_t>(value)),GetCurrentProcess(),
      &source,0,FALSE,DUPLICATE_SAME_ACCESS))return GetLastError();
  struct Close {HANDLE handle;~Close(){CloseHandle(handle);}} cleanup{source};
  if(!Valid(source,header.pipe_gate,false))return ERROR_INVALID_DATA;
  if(!DuplicateHandle(GetCurrentProcess(),source,GetCurrentProcess(),captured,kRights,FALSE,0))return GetLastError();
  return ERROR_SUCCESS;
}
}
