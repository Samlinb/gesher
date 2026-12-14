// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#include "private_system_view.h"
#include "private_assets_internal.h"
#include "../framework/app_container.h"
#include "../elf/system_linker_image.h"
#include <aclapi.h>
#include <bcrypt.h>
#include <sddl.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <string_view>
namespace gesher::usb_storage {
namespace {
struct Failure { DWORD code; };
void Need(bool ok, DWORD code = ERROR_INVALID_DATA) { if (!ok) throw Failure{code ? code : ERROR_GEN_FAILURE}; }
void Win(bool ok) { if (!ok) { const DWORD code = GetLastError(); throw Failure{code ? code : ERROR_GEN_FAILURE}; } }
void Check(DWORD status) { Need(status == ERROR_SUCCESS, status); }
struct Owned { HANDLE file = INVALID_HANDLE_VALUE; ~Owned() { if (file != INVALID_HANDLE_VALUE) CloseHandle(file); } };
struct Local { void* data = nullptr; ~Local() { if (data) LocalFree(data); } };
std::wstring Sid(PSID sid) { Local text; Win(ConvertSidToStringSidW(sid, reinterpret_cast<wchar_t**>(&text.data))); return static_cast<wchar_t*>(text.data); }
constexpr DWORD read_only = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
constexpr DWORD write_rights = GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | DELETE | WRITE_DAC | WRITE_OWNER | FILE_DELETE_CHILD;

bool IsReadOnlyCodeAsset(std::wstring_view relative) {
  const auto dot = relative.rfind(L'.');
  if (dot == std::wstring_view::npos) return false;
  const auto sep = relative.find_last_of(L"\\/");
  if (sep != std::wstring_view::npos && dot < sep) return false;
  const auto ext = relative.substr(dot);
  auto equals_ascii = [](std::wstring_view value, std::wstring_view lower_literal) {
    if (value.size() != lower_literal.size()) return false;
    for (size_t i = 0; i < value.size(); ++i) {
      const wchar_t ch = (value[i] >= L'A' && value[i] <= L'Z') ? static_cast<wchar_t>(value[i] - L'A' + L'a') : value[i];
      if (ch != lower_literal[i]) return false;
    }
    return true;
  };
  return equals_ascii(ext, L".jar") || equals_ascii(ext, L".apk") || equals_ascii(ext, L".dex");
}

void EnsureReadOnlyCodeAsset(const std::wstring& path) {
  const DWORD attrs = GetFileAttributesW(path.c_str());
  Win(attrs != INVALID_FILE_ATTRIBUTES);
  if ((attrs & FILE_ATTRIBUTE_READONLY) != 0) return;
  Win(SetFileAttributesW(path.c_str(), attrs | FILE_ATTRIBUTE_READONLY));
}
bool Omit(std::wstring_view path) {
  constexpr std::wstring_view ca = L"etc\\security\\cacerts";
  return path == ca || (path.starts_with(ca) && path.size() > ca.size() && path[ca.size()] == L'\\') || path.starts_with(L"etc\\security\\.gesher-cacerts") || path == L"etc\\security\\.gesher-trust-state" || path.starts_with(L"etc\\security\\.gesher-trust-state\\");
}
bool IsTrustedInstaller(PSID principal) {
  // The same exact machine-installer SID accepted by the installed runtime's
  // ProtectedAcl check. No other service SID or service-group membership fits.
  constexpr SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
  constexpr std::array<DWORD, 6> subauthorities{
      80, 956008885, 3418522649, 1831038044, 1853292631, 2271478464};
  if (!principal || !IsValidSid(principal) || static_cast<size_t>(*GetSidSubAuthorityCount(principal)) != subauthorities.size() ||
      std::memcmp(GetSidIdentifierAuthority(principal), &nt, sizeof(nt)) != 0) return false;
  for (DWORD i = 0; i < subauthorities.size(); ++i) {
    if (*GetSidSubAuthority(principal, i) != subauthorities[i]) return false;
  }
  return true;
}
void Verify(HANDLE file, PSID private_sid, PSID server_sid, bool source, bool ca = false,
            const char** failure_stage = nullptr) {
  const auto rejected = [failure_stage](const char* other, const char* installer, PSID principal) {
    if (!failure_stage) return;
    *failure_stage = other;
    // Classify only an already-public machine installer SID. Diagnostics
    // neither export arbitrary identities nor change the rejected ACL.
    if (IsTrustedInstaller(principal)) *failure_stage = installer;
  };
  PSID owner = nullptr; PACL dacl = nullptr; Local descriptor;
  if (failure_stage) *failure_stage = "data.private-system-view.source-security-query";
  Check(GetSecurityInfo(file, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
      &owner, nullptr, &dacl, nullptr, reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.data)));
  if (failure_stage) *failure_stage = "data.private-system-view.source-security";
  if (!owner || !(IsWellKnownSid(owner, WinLocalSystemSid) || (source && IsWellKnownSid(owner, WinBuiltinAdministratorsSid)))) {
    rejected("data.private-system-view.source-owner-other", "data.private-system-view.source-owner-trusted-installer", owner);
    Need(false, ERROR_ACCESS_DENIED);
  }
  if (!dacl || !IsValidAcl(dacl)) {
    if (failure_stage) *failure_stage = "data.private-system-view.source-invalid-acl";
    Need(false, ERROR_ACCESS_DENIED);
  }
  for (DWORD i = 0; i < dacl->AceCount; ++i) {
    void* pointer = nullptr; Win(GetAce(dacl, i, &pointer)); const auto* header = static_cast<ACE_HEADER*>(pointer);
    if (header->AceType == ACCESS_DENIED_ACE_TYPE) continue;
    if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) {
      if (failure_stage) *failure_stage = "data.private-system-view.source-ace-type";
      Need(false, ERROR_ACCESS_DENIED);
    }
    const auto* ace = static_cast<ACCESS_ALLOWED_ACE*>(pointer); const PSID trustee = const_cast<DWORD*>(&ace->SidStart);
    if (!IsValidSid(trustee)) {
      if (failure_stage) *failure_stage = "data.private-system-view.source-ace-sid";
      Need(false, ERROR_INVALID_SID);
    }
    // An inheritance-only allow template grants nothing on this source
    // object. Every pinned child is verified separately for effective grants.
    // Private destination ACLs retain their stricter policy.
    if (source && (header->AceFlags & INHERIT_ONLY_ACE)) continue;
    if (!(ace->Mask & write_rights)) continue;
    if (!(IsWellKnownSid(trustee, WinLocalSystemSid) || IsWellKnownSid(trustee, WinBuiltinAdministratorsSid) ||
        EqualSid(trustee, private_sid) || (ca && EqualSid(trustee, server_sid)) || (source && IsTrustedInstaller(trustee)))) {
      if (failure_stage && (header->AceFlags & INHERIT_ONLY_ACE))
        *failure_stage = "data.private-system-view.source-writer-inherit-only";
      else rejected("data.private-system-view.source-writer-other", "data.private-system-view.source-writer-trusted-installer", trustee);
      Need(false, ERROR_ACCESS_DENIED);
    }
  }
}
std::wstring Hex(const std::array<BYTE,32>& bytes) { constexpr wchar_t digits[]=L"0123456789abcdef"; std::wstring result; for (BYTE b:bytes) { result+=digits[b>>4]; result+=digits[b&15]; } return result; }
struct Pins {
  private_assets::Snapshot source, assets;
  std::shared_ptr<void> parent;
  std::shared_ptr<Owned> ca, trust_state;
};
constexpr std::wstring_view linker_leaf = system_linker::image::kRuntimeLeaf;
std::array<BYTE,32> LinkerIdentity(const std::array<BYTE,32>& source, const std::string& image) {
  // Do not adopt a cache generation created with service-default metadata.
  // Its immutable files remain untouched; this publication format gets a new
  // generation even when the packaged system assets and ELF bytes are equal.
  constexpr char format[]="Gesher private system view/linker security v2";
  std::string material(format,sizeof(format));
  material.append(reinterpret_cast<const char*>(source.data()),source.size());
  material+=image;
  BCRYPT_ALG_HANDLE algorithm=nullptr;
  Need(BCryptOpenAlgorithmProvider(&algorithm,BCRYPT_SHA256_ALGORITHM,nullptr,0)>=0,ERROR_GEN_FAILURE);
  std::array<BYTE,32> result{};
  const auto status=BCryptHash(algorithm,nullptr,0,reinterpret_cast<PUCHAR>(material.data()),
      static_cast<ULONG>(material.size()),result.data(),static_cast<ULONG>(result.size()));
  BCryptCloseAlgorithmProvider(algorithm,0);
  Need(status>=0,ERROR_GEN_FAILURE);
  return result;
}
void CheckLinker(const private_assets::Snapshot& assets,const std::string& image) {
  const auto entry=std::find_if(assets.entries.begin(),assets.entries.end(),
      [](const auto& item){return item.relative==linker_leaf;});
  Need(entry!=assets.entries.end()&&!entry->directory,ERROR_FILE_NOT_FOUND);
  LARGE_INTEGER length{},start{};
  Win(GetFileSizeEx(entry->file,&length));Need(length.QuadPart==static_cast<LONGLONG>(image.size()),ERROR_CRC);
  alignas(FILE_STREAM_INFO) std::array<BYTE,256> streams{};
  Win(GetFileInformationByHandleEx(entry->file,FileStreamInfo,streams.data(),static_cast<DWORD>(streams.size())));
  const auto* stream=reinterpret_cast<const FILE_STREAM_INFO*>(streams.data());
  constexpr std::wstring_view primary=L"::$DATA";
  Need(!stream->NextEntryOffset&&stream->StreamNameLength==primary.size()*sizeof(wchar_t)&&
      std::memcmp(stream->StreamName,primary.data(),stream->StreamNameLength)==0,ERROR_INVALID_DATA);
  Win(SetFilePointerEx(entry->file,start,nullptr,FILE_BEGIN));
  std::string actual(image.size(),'\0');DWORD read=0;
  Win(ReadFile(entry->file,actual.data(),static_cast<DWORD>(actual.size()),&read,nullptr));
  Need(read==actual.size()&&actual==image,ERROR_CRC);
}
void WriteLinker(const std::wstring& stage,const std::string& image) {
  auto path=stage+L"\\"+std::wstring(linker_leaf);
  if(!path.starts_with(L"\\\\?\\")) {
    Need(path.size()>3&&path[1]==L':'&&path[2]==L'\\',ERROR_INVALID_NAME);
    path=L"\\\\?\\"+path;
  }
  const auto parent=path.substr(0,path.find_last_of(L'\\'));
  Owned directory;directory.file=CreateFileW(parent.c_str(),FILE_READ_ATTRIBUTES|READ_CONTROL,
      FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
  Need(directory.file!=INVALID_HANDLE_VALUE,GetLastError());BY_HANDLE_FILE_INFORMATION info{};
  Win(GetFileInformationByHandle(directory.file,&info));
  Need((info.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)&&!(info.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT),ERROR_CANT_ACCESS_FILE);
  PSID owner=nullptr;PACL acl=nullptr;Local policy;
  Check(GetSecurityInfo(directory.file,SE_FILE_OBJECT,OWNER_SECURITY_INFORMATION|DACL_SECURITY_INFORMATION,
      &owner,nullptr,&acl,nullptr,reinterpret_cast<PSECURITY_DESCRIPTOR*>(&policy.data)));
  Need(owner&&IsValidSid(owner)&&acl&&IsValidAcl(acl),ERROR_ACCESS_DENIED);
  SECURITY_DESCRIPTOR descriptor{};
  Win(InitializeSecurityDescriptor(&descriptor,SECURITY_DESCRIPTOR_REVISION));
  Win(SetSecurityDescriptorOwner(&descriptor,owner,FALSE));
  Win(SetSecurityDescriptorDacl(&descriptor,TRUE,acl,FALSE));
  Win(SetSecurityDescriptorControl(&descriptor,SE_DACL_PROTECTED,SE_DACL_PROTECTED));
  SECURITY_ATTRIBUTES security{sizeof(security),&descriptor,FALSE};
  Owned file;
  file.file=CreateFileW(path.c_str(),GENERIC_WRITE,0,
      &security,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
  Need(file.file!=INVALID_HANDLE_VALUE,GetLastError());DWORD written=0;
  Win(WriteFile(file.file,image.data(),static_cast<DWORD>(image.size()),&written,nullptr));
  Need(written==image.size(),ERROR_WRITE_FAULT);Win(FlushFileBuffers(file.file));
}
DWORD SourceContent(const private_assets::Snapshot& assets,std::array<BYTE,32>* result) {
  // Hash uses the pinned inventory's internal tree, not its public entry view.
  // Retain the complete asset pins while independently pinning the source-only
  // inventory; the canonical generated file is verified separately above.
  private_assets::Snapshot source;
  const auto status=private_assets::Pin(assets.path,[](std::wstring_view relative){
      return relative==linker_leaf||Omit(relative);},&source);
  if(status!=ERROR_SUCCESS)return status;
  return private_assets::Hash(source,false,result);
}
void CaDirectory(const std::wstring& path, PSID private_sid, PSID server_sid, PSID runtime_capability, std::shared_ptr<Owned>* result) {
  const auto sddl = L"O:SYG:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;"+Sid(private_sid)+L")(A;OICI;FA;;;"+Sid(server_sid)+L")(A;OICI;RC;;;OW)S:(ML;OICI;NW;;;LW)";
  Local descriptor; Win(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.data), nullptr));
  SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor.data, FALSE};
  if (!CreateDirectoryW(path.c_str(), &attributes)) Need(GetLastError() == ERROR_ALREADY_EXISTS, GetLastError());
  auto pin=std::make_shared<Owned>(); pin->file=CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES|READ_CONTROL|WRITE_DAC|WRITE_OWNER,
      FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
  Need(pin->file != INVALID_HANDLE_VALUE, GetLastError()); BY_HANDLE_FILE_INFORMATION info{}; Win(GetFileInformationByHandle(pin->file,&info));
  Need((info.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)&&!(info.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT),ERROR_CANT_ACCESS_FILE);
  Verify(pin->file,private_sid,server_sid,false,true);
  Check(appcontainer::Grant(path, server_sid, FILE_ALL_ACCESS, true));
  Check(appcontainer::Grant(path, runtime_capability, read_only, true));
  *result=std::move(pin);
}
void BoundGenerations(const std::wstring& path) {
  // A caller may retain a DELETE-access pin. This read-only opener must share
  // that access; the pin's own sharing still excludes deletion and renaming.
  Owned directory; directory.file=CreateFileW(path.c_str(),FILE_LIST_DIRECTORY,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
  Need(directory.file!=INVALID_HANDLE_VALUE,GetLastError()); std::array<BYTE,4096> buffer{}; bool restart=true; unsigned count=0;
  for (;;) {
    if (!GetFileInformationByHandleEx(directory.file,restart?FileIdBothDirectoryRestartInfo:FileIdBothDirectoryInfo,buffer.data(),static_cast<DWORD>(buffer.size()))) { Need(GetLastError()==ERROR_NO_MORE_FILES,GetLastError()); break; }
    restart=false; size_t at=0;
    for (;;) { Need(at<=buffer.size()-offsetof(FILE_ID_BOTH_DIR_INFO,FileName)); const auto* item=reinterpret_cast<FILE_ID_BOTH_DIR_INFO*>(buffer.data()+at);
      Need(item->FileNameLength%2==0&&item->FileNameLength<=buffer.size()-at-offsetof(FILE_ID_BOTH_DIR_INFO,FileName));
      std::wstring_view name(item->FileName,item->FileNameLength/2); if(name!=L"."&&name!=L"..")Need(++count<=32,ERROR_NOT_ENOUGH_QUOTA);
      if(!item->NextEntryOffset)break;Need(item->NextEntryOffset>=offsetof(FILE_ID_BOTH_DIR_INFO,FileName)&&item->NextEntryOffset<=buffer.size()-at);at+=item->NextEntryOffset;
    }
  }
}
}
DWORD PreparePrivateSystemView(const std::wstring& runtime, const std::wstring& realm,
    PSID private_sid, PSID server_sid, PSID runtime_capability,
    std::wstring* view, std::shared_ptr<void>* lifetime, const char** startup_stage) try {
  const auto step = [startup_stage](const char* name) { if (startup_stage) *startup_stage = name; };
  step("data.private-system-view.arguments");
  Need(view && view->empty() && lifetime && !*lifetime && private_sid && server_sid && runtime_capability &&
      IsValidSid(private_sid)&&IsValidSid(server_sid)&&IsValidSid(runtime_capability),ERROR_INVALID_PARAMETER);
  auto pins=std::make_shared<Pins>();
  step("data.private-system-view.source-pin");
  Check(private_assets::Pin(runtime+L"\\system",Omit,&pins->source));
  Need(std::none_of(pins->source.entries.begin(),pins->source.entries.end(),
      [](const auto& entry){return entry.relative==linker_leaf;}),ERROR_INVALID_DATA);
  step("data.private-system-view.source-security");
  for(const auto& entry:pins->source.entries) Verify(entry.file,private_sid,server_sid,true,false,startup_stage);
  step("data.private-system-view.source-security-namespace");
  Need(std::any_of(pins->source.entries.begin(),pins->source.entries.end(),[](const auto& entry){return entry.directory&&entry.relative==L"etc\\security";}),ERROR_PATH_NOT_FOUND);
  std::array<BYTE,32> identity{},content{};
  step("data.private-system-view.source-identity-hash");Check(private_assets::Hash(pins->source,true,&identity));
  step("data.private-system-view.source-content-hash");Check(private_assets::Hash(pins->source,false,&content));
  const auto parent=realm+L"\\system-views";
  step("data.private-system-view.parent-directory");Check(private_assets::Directory(parent,private_sid,server_sid,&pins->parent,startup_stage));
  // The trusted native authority publishes the canonical linker identity.
  // SystemServer and apps are contained and cannot create system files.
  const auto linker=system_linker::image::BuildImage();
  const auto name=Hex(LinkerIdentity(identity,linker)),target=parent+L"\\system-"+name,stage=parent+L"\\building-"+name;
  step("data.private-system-view.target-existence");const DWORD existing=GetFileAttributesW(target.c_str());
  if(existing==INVALID_FILE_ATTRIBUTES) {
    Need(GetLastError()==ERROR_FILE_NOT_FOUND||GetLastError()==ERROR_PATH_NOT_FOUND,GetLastError());
    step("data.private-system-view.generation-limit");BoundGenerations(parent);
    step("data.private-system-view.copy");
    Check(private_assets::Copy(pins->source,stage,private_sid,Omit));
    step("data.private-system-view.linker-write");WriteLinker(stage,linker);
    private_assets::Snapshot copied;
    step("data.private-system-view.copy-pin");Check(private_assets::Pin(stage,Omit,&copied));std::array<BYTE,32> actual{},after{};
    step("data.private-system-view.copy-hash");Check(SourceContent(copied,&actual));CheckLinker(copied,linker);
    step("data.private-system-view.source-recheck");Check(private_assets::Hash(pins->source,true,&after));Need(actual==content&&after==identity,ERROR_CRC);
    copied={};
    step("data.private-system-view.publish");Win(MoveFileExW(stage.c_str(),target.c_str(),MOVEFILE_WRITE_THROUGH));
  }
  step("data.private-system-view.target-pin");Check(private_assets::Pin(target,Omit,&pins->assets));std::array<BYTE,32> actual{};
  step("data.private-system-view.target-hash");Check(SourceContent(pins->assets,&actual));Need(actual==content,ERROR_CRC);CheckLinker(pins->assets,linker);
  // Final name is published before exposing any read capability. A crash can
  // finish these idempotent ACL grants without rewriting published asset data.
  for(const auto& entry:pins->assets.entries) {
    step(entry.relative==linker_leaf?"data.private-system-view.linker-security":"data.private-system-view.target-security");
    Verify(entry.file,private_sid,server_sid,false);
    // Pin walks the tree relative to held directories and therefore accepts
    // assets beyond MAX_PATH. Grant reopens each exact object through Win32;
    // use its extended local name too. Snapshot::path is already an absolute,
    // normalized drive path, and the pinned inventory rejects reparse points.
    const auto path=L"\\\\?\\"+pins->assets.path+(entry.relative.empty()?L"":L"\\"+entry.relative);
    if (!entry.directory && IsReadOnlyCodeAsset(entry.relative)) {
      step("data.private-system-view.readonly-code-asset");
      EnsureReadOnlyCodeAsset(path);
    }
    step("data.private-system-view.capability-grant");Check(appcontainer::Grant(path,runtime_capability,read_only,entry.directory));
    step("data.private-system-view.server-grant");Check(appcontainer::Grant(path,server_sid,read_only,entry.directory));
  }
  const auto native_target=L"\\\\?\\"+pins->assets.path;
  step("data.private-system-view.ca-directory");CaDirectory(native_target+L"\\etc\\security\\cacerts",private_sid,server_sid,runtime_capability,&pins->ca);
  step("data.private-system-view.trust-state-directory");CaDirectory(native_target+L"\\etc\\security\\.gesher-trust-state",private_sid,server_sid,runtime_capability,&pins->trust_state);
  *view=target;*lifetime=std::move(pins);return ERROR_SUCCESS;
} catch(const Failure& failure){return failure.code;}catch(...){return ERROR_NOT_ENOUGH_MEMORY;}
DWORD GrantPrivateSystemViewReader(const std::wstring& view, PSID reader) try {
  Need(!view.empty() && reader && IsValidSid(reader), ERROR_INVALID_PARAMETER);
  private_assets::Snapshot assets;
  Check(private_assets::Pin(view, Omit, &assets));
  // Each published entry has its own protected DACL, as for the capability.
  for (const auto& entry : assets.entries) {
    const auto path=L"\\\\?\\"+assets.path+(entry.relative.empty()?L"":L"\\"+entry.relative);
    Check(appcontainer::Grant(path, reader, read_only, entry.directory));
  }
  const auto native=L"\\\\?\\"+assets.path;
  for (const auto* leaf : {L"\\etc\\security\\cacerts", L"\\etc\\security\\.gesher-trust-state"})
    Check(appcontainer::Grant(native+leaf, reader, read_only, true));
  return ERROR_SUCCESS;
} catch(const Failure& failure){return failure.code;}catch(...){return ERROR_NOT_ENOUGH_MEMORY;}
}
