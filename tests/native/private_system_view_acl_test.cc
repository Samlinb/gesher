// SPDX-License-Identifier: Apache-2.0
// Isolated NTFS ACL controls for the real private-system-view verifier.
// This does not qualify a complete installed runtime or private-account launch.
#include "../../compat/usb_storage/private_system_view.cc"
// Isolated wrapper truncation control; the NT fallback queries the real mapping.
#include <psapi.h>
static bool truncate_mapping_name = false;
static DWORD WINAPI MappingNameBoundary(HANDLE process, LPVOID address, LPWSTR name, DWORD size) {
  const auto length = ::GetMappedFileNameW(process, address, name, truncate_mapping_name ? 32 : size);
  if (truncate_mapping_name && length) SetLastError(ERROR_MORE_DATA);
  return length;
}
#undef GetMappedFileNameW
#define GetMappedFileNameW MappingNameBoundary
#include "../../compat/posix/src/mapped_file_name.h"
#undef GetMappedFileNameW
#include <cstdio>
#include <stdexcept>

using namespace gesher::usb_storage;
namespace {
struct AclFixtureFailure : std::runtime_error {
  DWORD code;
  AclFixtureFailure(const char* message, DWORD error) : std::runtime_error(message), code(error) {}
};
void RequireAcl(bool value, const char* message) {
  if (!value) throw AclFixtureFailure(message, GetLastError());
}
struct AclTree {
  std::vector<std::wstring> created;
  ~AclTree() { for (auto it = created.rbegin(); it != created.rend(); ++it) RemoveDirectoryW(it->c_str()); }
  void Create(const std::wstring& path, const std::wstring& policy) {
    Local descriptor;
    RequireAcl(ConvertStringSecurityDescriptorToSecurityDescriptorW(policy.c_str(), SDDL_REVISION_1,
        reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.data), nullptr), "parse isolated ACL fixture");
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor.data, FALSE};
    RequireAcl(CreateDirectoryW(path.c_str(), &attributes), "create exclusive ACL fixture directory");
    created.push_back(path);
  }
};
std::unique_ptr<Owned> OpenAcl(const std::wstring& path) {
  auto result = std::make_unique<Owned>();
  result->file = CreateFileW(path.c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  RequireAcl(result->file != INVALID_HANDLE_VALUE, "open actual ACL fixture");
  return result;
}
bool ActualAce(HANDLE file, WELL_KNOWN_SID_TYPE who, BYTE required, BYTE forbidden, PSID exact = nullptr) {
  PACL acl = nullptr; Local descriptor;
  RequireAcl(GetSecurityInfo(file, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
      &acl, nullptr, reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.data)) == ERROR_SUCCESS && acl,
      "query actual NTFS DACL");
  for (DWORD i = 0; i < acl->AceCount; ++i) {
    void* pointer = nullptr; RequireAcl(GetAce(acl, i, &pointer), "inspect actual NTFS ACE");
    const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(pointer);
    if (ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE &&
        (ace->Header.AceFlags & required) == required && !(ace->Header.AceFlags & forbidden) &&
        (ace->Mask & (FILE_WRITE_DATA | GENERIC_ALL)) &&
        (exact ? EqualSid(const_cast<DWORD*>(&ace->SidStart), exact) :
                 IsWellKnownSid(const_cast<DWORD*>(&ace->SidStart), who))) return true;
  }
  return false;
}
std::unique_ptr<Owned> RestrictedQueryToken() {
  auto primary = std::make_unique<Owned>();
  RequireAcl(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &primary->file), "query fixture token");
  DWORD bytes = 0;
  GetTokenInformation(primary->file, TokenPrivileges, nullptr, 0, &bytes);
  RequireAcl(bytes >= sizeof(TOKEN_PRIVILEGES), "size token privilege inventory");
  std::vector<BYTE> privileges(bytes);
  RequireAcl(GetTokenInformation(primary->file, TokenPrivileges, privileges.data(), bytes, &bytes), "read token privileges");
  const auto* inventory = reinterpret_cast<const TOKEN_PRIVILEGES*>(privileges.data());
  BYTE world[SECURITY_MAX_SID_SIZE]{}; DWORD sid_bytes = sizeof(world);
  RequireAcl(CreateWellKnownSid(WinWorldSid, nullptr, world, &sid_bytes), "create World restriction SID");
  SID_AND_ATTRIBUTES restriction{world, 0};
  auto restricted = std::make_unique<Owned>();
  // Remove every privilege from this disposable clone, including change-notify.
  // The additional restricting SID makes both access-check passes require World;
  // the process token and thread identity are never changed or impersonated.
  RequireAcl(CreateRestrictedToken(primary->file, 0, 0, nullptr, inventory->PrivilegeCount,
      const_cast<LUID_AND_ATTRIBUTES*>(inventory->Privileges), 1, &restriction, &restricted->file),
      "create privilege-free restricted access-check token");
  RequireAcl(IsTokenRestricted(restricted->file), "actual query token is restricted");
  auto query = std::make_unique<Owned>();
  RequireAcl(DuplicateTokenEx(restricted->file, TOKEN_QUERY, nullptr, SecurityIdentification,
      TokenImpersonation, &query->file), "retain only identification query rights");
  TOKEN_PRIVILEGES none{}; bytes = sizeof(none);
  RequireAcl(GetTokenInformation(query->file, TokenPrivileges, &none, bytes, &bytes) && none.PrivilegeCount == 0,
      "query token has no privileges");
  return query;
}
void FileAddAccess(const char* name, HANDLE file, HANDLE query, bool expected) {
  Local descriptor;
  RequireAcl(GetSecurityInfo(file, SE_FILE_OBJECT,
      OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
      nullptr, nullptr, nullptr, nullptr, reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.data)) == ERROR_SUCCESS,
      "query complete actual descriptor for kernel AccessCheck");
  GENERIC_MAPPING mapping{FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
  alignas(PRIVILEGE_SET) BYTE privileges[1024]{};
  DWORD privilege_bytes = sizeof(privileges), granted = 0; BOOL allowed = FALSE;
  RequireAcl(AccessCheck(descriptor.data, query, FILE_ADD_FILE, &mapping,
      reinterpret_cast<PRIVILEGE_SET*>(privileges), &privilege_bytes, &granted, &allowed), "kernel file-add AccessCheck");
  std::printf("System-view kernel AccessCheck %s: allowed=%d granted=%lu\n", name, allowed != FALSE, granted);
  RequireAcl((allowed != FALSE) == expected && ((granted & FILE_ADD_FILE) != 0) == expected,
      "kernel effective write access disagrees with the IO/effective ACE premise");
}
void VerifyCase(const char* name, HANDLE file, PSID private_sid, PSID server_sid, bool source, bool allowed) {
  if (source) {
    PSID owner = nullptr; Local descriptor;
    RequireAcl(GetSecurityInfo(file, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr,
        nullptr, nullptr, reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.data)) == ERROR_SUCCESS && owner &&
        (IsWellKnownSid(owner, WinLocalSystemSid) || IsWellKnownSid(owner, WinBuiltinAdministratorsSid)),
        "source ACL control must have a real trusted owner, not fail on ownership");
  }
  DWORD status = ERROR_SUCCESS; const char* stage = nullptr;
  try { Verify(file, private_sid, server_sid, source, false, &stage); }
  catch (const Failure& failure) { status = failure.code; }
  std::printf("System-view ACL %s: status=%lu stage=%s\n", name, status, stage ? stage : "none");
  RequireAcl(allowed ? status == ERROR_SUCCESS : status == ERROR_ACCESS_DENIED,
      "production verifier disagrees with the actual ACL contract");
}
void GeneratedLinkerAsset() {
  wchar_t temporary[MAX_PATH]{};
  RequireAcl(GetTempPathW(MAX_PATH,temporary),"locate owned linker fixture parent");
  const auto root=std::wstring(temporary)+L"gesher-linker-asset-"+
      std::to_wstring(GetCurrentProcessId())+L"-"+std::to_wstring(GetTickCount64())+std::wstring(180,L'x');
  Owned token;RequireAcl(OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&token.file),"query owned fixture identity");
  DWORD needed=0;GetTokenInformation(token.file,TokenUser,nullptr,0,&needed);
  std::vector<BYTE> user(needed);
  RequireAcl(needed&&GetTokenInformation(token.file,TokenUser,user.data(),needed,&needed),"read owned fixture identity");
  const auto me=Sid(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid);
  const auto policy=L"O:"+me+L"D:P(A;OICI;FA;;;"+me+L")(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;;FR;;;WD)";
  Local root_policy;RequireAcl(ConvertStringSecurityDescriptorToSecurityDescriptorW(policy.c_str(),SDDL_REVISION_1,
      reinterpret_cast<PSECURITY_DESCRIPTOR*>(&root_policy.data),nullptr),"create owned non-inheritable metadata control");
  SECURITY_ATTRIBUTES root_security{sizeof(root_security),root_policy.data,FALSE};
  RequireAcl(CreateDirectoryW((L"\\\\?\\"+root).c_str(),&root_security),"create exclusive linker fixture");
  const auto base=root+L"\\payload",linker=root+L"\\"+std::wstring(linker_leaf),extra=root+L"\\unexpected";
  struct Cleanup {
    std::wstring root,base,linker,extra;
    ~Cleanup(){DeleteFileW((L"\\\\?\\"+linker+L":unexpected").c_str());DeleteFileW((L"\\\\?\\"+extra).c_str());
      DeleteFileW((L"\\\\?\\"+linker).c_str());DeleteFileW((L"\\\\?\\"+base).c_str());RemoveDirectoryW((L"\\\\?\\"+root).c_str());}
  } cleanup{root,base,linker,extra};
  const auto write=[](const std::wstring& path,const std::string& bytes){
    Owned file;file.file=CreateFileW((L"\\\\?\\"+path).c_str(),GENERIC_WRITE,0,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    RequireAcl(file.file!=INVALID_HANDLE_VALUE,"write owned linker fixture file");DWORD count=0;
    RequireAcl(WriteFile(file.file,bytes.data(),static_cast<DWORD>(bytes.size()),&count,nullptr)&&count==bytes.size(),
        "write exact linker fixture bytes");
  };
  write(base,"original system asset");
  std::array<BYTE,32> original{},actual{};
  {
    private_assets::Snapshot source;
    RequireAcl(private_assets::Pin(root,Omit,&source)==ERROR_SUCCESS&&
        private_assets::Hash(source,false,&original)==ERROR_SUCCESS,"hash original system inventory");
  }
  const auto image=gesher::system_linker::image::BuildImage();
  const auto mapping_name=[](HANDLE file){
    Owned section;section.file=CreateFileMappingW(file,nullptr,PAGE_READONLY,0,0,nullptr);
    RequireAcl(section.file!=nullptr,"create actual readonly system asset section");
    void* view=MapViewOfFile(section.file,FILE_MAP_READ,0,0,0);
    RequireAcl(view!=nullptr,"map actual system asset");
    const auto name=gesher::MappedNtFileName(view);
    truncate_mapping_name = true;
    const auto truncated=gesher::MappedNtFileName(view);
    truncate_mapping_name = false;
    UnmapViewOfFile(view);
    wchar_t final[32768]{};
    SetLastError(ERROR_SUCCESS);
    const auto length=GetFinalPathNameByHandleW(file,final,32768,FILE_NAME_NORMALIZED|VOLUME_NAME_NT);
    const auto error=GetLastError();
    RequireAcl(length&&length<32768,"query the mapped fixture's normalized NT name");
    FILE_ID_INFO expected{};
    RequireAcl(GetFileInformationByHandleEx(file,FileIdInfo,&expected,sizeof(expected)),"query mapped fixture file identity");
    const auto exact_file=[&](const std::wstring& mapped){
      // Windows may preserve a short ancestor in the section's name while
      // normalizing it in GetFinalPathNameByHandle. Resolve the actual NT name;
      // never accept a prefix, matching bytes, or merely another valid file.
      RequireAcl(mapped.starts_with(L"\\Device\\"),"mapping must report an actual NT device name");
      Owned named;named.file=CreateFileW((L"\\\\?\\GLOBALROOT"+mapped).c_str(),FILE_READ_ATTRIBUTES,
          FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
      RequireAcl(named.file!=INVALID_HANDLE_VALUE,"open actual mapped NT name");
      FILE_ID_INFO actual{};FILE_ATTRIBUTE_TAG_INFO attributes{};
      RequireAcl(GetFileInformationByHandleEx(named.file,FileIdInfo,&actual,sizeof(actual))&&
          GetFileInformationByHandleEx(named.file,FileAttributeTagInfo,&attributes,sizeof(attributes))&&
          !(attributes.FileAttributes&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY))&&
          actual.VolumeSerialNumber==expected.VolumeSerialNumber&&
          !std::memcmp(actual.FileId.Identifier,expected.FileId.Identifier,16),
          "mapping name must identify the exact original mapped file");
      wchar_t normalized[32768]{};
      const auto n=GetFinalPathNameByHandleW(named.file,normalized,32768,FILE_NAME_NORMALIZED|VOLUME_NAME_NT);
      RequireAcl(n==length&&n<32768&&std::wstring(normalized,n)==std::wstring(final,length),
          "mapped NT name and original handle must normalize to the same actual file");
    };
    if(name.size()!=length)std::fprintf(stderr,"mapping spelling lengths: mapped=%zu normalized=%lu handle-error=%lu\n",name.size(),length,error);
    exact_file(name);
    exact_file(truncated);
    return name;
  };
  std::wstring canonical_name;
  WriteLinker(root,image);
  {
    auto parent=OpenAcl(L"\\\\?\\"+root),asset=OpenAcl(L"\\\\?\\"+linker);
    Local parent_policy,asset_policy;PSID parent_owner=nullptr,asset_owner=nullptr;PACL acl=nullptr;
    RequireAcl(GetSecurityInfo(parent->file,SE_FILE_OBJECT,OWNER_SECURITY_INFORMATION,&parent_owner,nullptr,nullptr,
        nullptr,reinterpret_cast<PSECURITY_DESCRIPTOR*>(&parent_policy.data))==ERROR_SUCCESS&&
        GetSecurityInfo(asset->file,SE_FILE_OBJECT,OWNER_SECURITY_INFORMATION|DACL_SECURITY_INFORMATION,&asset_owner,nullptr,&acl,
        nullptr,reinterpret_cast<PSECURITY_DESCRIPTOR*>(&asset_policy.data))==ERROR_SUCCESS&&
        parent_owner&&asset_owner&&EqualSid(parent_owner,asset_owner),"generated asset must retain the verified staging owner's identity");
    bool marker=false;
    for(DWORD i=0;acl&&i<acl->AceCount;++i){void* raw=nullptr;RequireAcl(GetAce(acl,i,&raw),"inspect generated asset ACL");
      const auto* ace=static_cast<ACCESS_ALLOWED_ACE*>(raw);
      if(ace->Header.AceType==ACCESS_ALLOWED_ACE_TYPE&&!(ace->Header.AceFlags&INHERIT_ONLY_ACE)&&
          IsWellKnownSid(const_cast<DWORD*>(&ace->SidStart),WinWorldSid)&&(ace->Mask&FILE_GENERIC_READ)==FILE_GENERIC_READ)marker=true;
    }
    RequireAcl(marker,"generated asset must copy the staging DACL instead of the service token's default DACL");
  }
  DWORD duplicate=0;try{WriteLinker(root,image);}catch(const Failure& failure){duplicate=failure.code;}
  RequireAcl(duplicate==ERROR_FILE_EXISTS,"publication must not overwrite an existing system image");
  {
    private_assets::Snapshot assets;
    RequireAcl(private_assets::Pin(root,Omit,&assets)==ERROR_SUCCESS,"pin actual generated system asset");
    CheckLinker(assets,image);
    const auto entry=std::find_if(assets.entries.begin(),assets.entries.end(),
        [](const auto& item){return item.relative==linker_leaf;});
    canonical_name=mapping_name(entry->file);
    RequireAcl(SourceContent(assets,&actual)==ERROR_SUCCESS&&actual==original,
        "generated asset must preserve comparison of every original source asset");
    for(DWORD access:{GENERIC_WRITE,DELETE}){
      Owned denied;denied.file=CreateFileW((L"\\\\?\\"+linker).c_str(),access,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
          nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
      const auto error=GetLastError();
      RequireAcl(denied.file==INVALID_HANDLE_VALUE&&error==ERROR_SHARING_VIOLATION,
          "retained system inventory must deny writers and deletion");
    }
  }
  auto corrupt=image;corrupt[0]^=1;write(linker,corrupt);
  {
    private_assets::Snapshot assets;
    RequireAcl(private_assets::Pin(root,Omit,&assets)==ERROR_SUCCESS,"pin corrupt image control");
    DWORD rejected=0;try{CheckLinker(assets,image);}catch(const Failure& failure){rejected=failure.code;}
    RequireAcl(rejected==ERROR_CRC,"a cached generation must reject changed linker bytes");
  }
  write(linker,image);write(linker+L":unexpected","hidden alternate stream");
  {
    private_assets::Snapshot assets;
    RequireAcl(private_assets::Pin(root,Omit,&assets)==ERROR_SUCCESS,"pin alternate-stream image control");
    DWORD rejected=0;try{CheckLinker(assets,image);}catch(const Failure& failure){rejected=failure.code;}
    RequireAcl(rejected==ERROR_INVALID_DATA,"canonical linker must reject extra streams");
  }
  RequireAcl(DeleteFileW((L"\\\\?\\"+linker+L":unexpected").c_str()),"remove owned alternate-stream control");
  write(extra,"unexpected system asset");
  {
    private_assets::Snapshot assets;
    RequireAcl(private_assets::Pin(root,Omit,&assets)==ERROR_SUCCESS&&SourceContent(assets,&actual)==ERROR_SUCCESS&&
        actual!=original,"source inventory must still detect additional unexpected files");
  }
  auto changed=original;changed[0]^=1;
  RequireAcl(LinkerIdentity(original,image)!=LinkerIdentity(original,corrupt)&&
      LinkerIdentity(original,image)!=LinkerIdentity(changed,image),"generation must bind source identity and linker image");
  write(extra,image);
  {
    Owned clone;clone.file=CreateFileW((L"\\\\?\\"+extra).c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr);
    RequireAcl(clone.file!=INVALID_HANDLE_VALUE&&mapping_name(clone.file)!=canonical_name,
        "identical bytes in another real mapping must not impersonate the linker file");
    int ordinary=0;
    RequireAcl(gesher::MappedNtFileName(&ordinary).empty(),"private stack memory must not acquire a file name");
  }
  std::puts("System-view linker: real NTFS publication, complete source hash, immutable pins, byte/stream/extra-file rejection passed");
}

void ReadOnlyCodeAssets() {
  RequireAcl(IsReadOnlyCodeAsset(L"framework\\org.apache.http.legacy.jar"), "detect .jar code asset");
  RequireAcl(IsReadOnlyCodeAsset(L"framework\\CORE.JAR"), "detect uppercase .JAR code asset");
  RequireAcl(IsReadOnlyCodeAsset(L"priv-app\\GmsCore\\base.apk"), "detect .apk code asset");
  RequireAcl(IsReadOnlyCodeAsset(L"classes2.dex"), "detect .dex code asset");
  RequireAcl(!IsReadOnlyCodeAsset(L""), "ignore empty relative path");
  RequireAcl(!IsReadOnlyCodeAsset(L"bin\\linker64"), "ignore extensionless binary");
  RequireAcl(!IsReadOnlyCodeAsset(L"lib64\\libc.so"), "ignore native shared library");
  RequireAcl(!IsReadOnlyCodeAsset(L"dir.jar\\nested_file"), "ignore extension on parent directory");
  RequireAcl(!IsReadOnlyCodeAsset(L"jar"), "ignore filename without dot");

  wchar_t temporary[MAX_PATH]{};
  RequireAcl(GetTempPathW(MAX_PATH, temporary), "get temp path for readonly code asset fixture");
  const std::wstring root = std::wstring(temporary) + L"gesher-readonly-asset-" +
      std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
  const std::wstring framework = root + L"\\framework";
  const std::wstring app = root + L"\\app";
  const std::wstring etc = root + L"\\etc";
  const std::wstring jar = framework + L"\\org.apache.http.legacy.jar";
  const std::wstring apk = app + L"\\Test.apk";
  const std::wstring dex = framework + L"\\classes.dex";
  const std::wstring hosts = etc + L"\\hosts";

  struct FixtureCleanup {
    std::vector<std::wstring> files;
    std::vector<std::wstring> dirs;
    ~FixtureCleanup() {
      for (const auto& f : files) {
        SetFileAttributesW(f.c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(f.c_str());
      }
      for (auto it = dirs.rbegin(); it != dirs.rend(); ++it) {
        SetFileAttributesW(it->c_str(), FILE_ATTRIBUTE_NORMAL);
        RemoveDirectoryW(it->c_str());
      }
    }
  } cleanup{{jar, apk, dex, hosts}, {root, framework, app, etc}};

  for (const auto& dir : cleanup.dirs) {
    RequireAcl(CreateDirectoryW(dir.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS,
        "create readonly code asset fixture directory");
  }

  auto write = [](const std::wstring& file, const std::string& bytes) {
    Owned out;
    out.file = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    RequireAcl(out.file != INVALID_HANDLE_VALUE, "write readonly code asset fixture file");
    DWORD written = 0;
    RequireAcl(WriteFile(out.file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
        written == bytes.size(), "write readonly code asset bytes");
  };
  write(jar, "jar");
  write(apk, "apk");
  write(dex, "dex");
  write(hosts, "127.0.0.1 localhost\n");

  private_assets::Snapshot assets;
  RequireAcl(private_assets::Pin(root, Omit, &assets) == ERROR_SUCCESS,
      "pin readonly code asset tree with FILE_SHARE_READ");
  for (const auto& entry : assets.entries) {
    if (!entry.directory && IsReadOnlyCodeAsset(entry.relative)) {
      const auto ext_path = L"\\\\?\\" + assets.path + L"\\" + entry.relative;
      EnsureReadOnlyCodeAsset(ext_path);
      EnsureReadOnlyCodeAsset(ext_path);
    }
  }
  auto is_readonly = [](const std::wstring& file) {
    const DWORD attrs = GetFileAttributesW(file.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY) != 0;
  };
  RequireAcl(is_readonly(jar), "jar file marked FILE_ATTRIBUTE_READONLY while pinned");
  RequireAcl(is_readonly(apk), "apk file marked FILE_ATTRIBUTE_READONLY while pinned");
  RequireAcl(is_readonly(dex), "dex file marked FILE_ATTRIBUTE_READONLY while pinned");
  RequireAcl(!is_readonly(hosts), "non-code asset left writable attribute unchanged");
  std::puts("System-view readonly code assets: .jar/.apk/.dex attribute enforcement under active Pin passed");
}
}

int wmain(int argc, wchar_t** argv) try {
  const std::wstring_view mode = argc == 2 ? argv[1] : L"--all";
  if(mode==L"--all"||mode==L"--linker-image")GeneratedLinkerAsset();
  if(mode==L"--linker-image"&&argc==2)return 0;
  if(mode==L"--all"||mode==L"--readonly-code-assets")ReadOnlyCodeAssets();
  if(mode==L"--readonly-code-assets"&&argc==2)return 0;
  RequireAcl(argc <= 2 && (mode == L"--all" || mode == L"--trusted-installer" || mode == L"--inherit-only" ||
      mode == L"--negative-controls"), "choose a fixed ACL contract group");
  // No token privileges are enabled or altered. The elevated Windows runner
  // can assign its existing Administrators owner to its own new fixture.
  wchar_t temporary[MAX_PATH]{};
  RequireAcl(GetTempPathW(MAX_PATH, temporary), "get isolated fixture parent");
  const std::wstring root = std::wstring(temporary) + L"gesher-source-acl-" +
      std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
  const std::wstring trusted = L"O:BAG:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";
  AclTree tree; tree.Create(root, trusted);
  Local private_text, server_text;
  RequireAcl(ConvertStringSidToSidW(L"S-1-5-21-100-200-300-400", reinterpret_cast<PSID*>(&private_text.data)) &&
      ConvertStringSidToSidW(L"S-1-15-2-100-200-300-400-500-600-700", reinterpret_cast<PSID*>(&server_text.data)),
      "create isolated verifier principals");
  const PSID private_sid = private_text.data, server_sid = server_text.data;
  const auto query = RestrictedQueryToken();
  {
    auto directory = OpenAcl(root);
    VerifyCase("trusted-source", directory->file, private_sid, server_sid, true, true);
    VerifyCase("private-output-stays-system-owned", directory->file, private_sid, server_sid, false, false);
  }
  {
    const auto path = root + L"\\generation-enumeration";
    tree.Create(path, trusted);
    auto pin = std::make_unique<Owned>();
    pin->file = CreateFileW(path.c_str(), FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    RequireAcl(pin->file != INVALID_HANDLE_VALUE, "retain actual all-access generation pin without delete sharing");
    BoundGenerations(path);
    auto deletion = std::make_unique<Owned>();
    deletion->file = CreateFileW(path.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    const DWORD delete_error = GetLastError();
    RequireAcl(deletion->file == INVALID_HANDLE_VALUE && delete_error == ERROR_SHARING_VIOLATION,
        "generation pin still rejects a concurrent DELETE open");
    const auto renamed = root + L"\\renamed-generation";
    const BOOL moved = MoveFileExW(path.c_str(), renamed.c_str(), 0);
    const DWORD move_error = GetLastError();
    if (moved) tree.created.push_back(renamed);
    RequireAcl(!moved && move_error == ERROR_SHARING_VIOLATION,
        "generation pin still rejects an actual rename");
    std::puts("System-view generations: read-only enumeration succeeded; retained pin denied DELETE and rename");
  }
  if (mode == L"--all" || mode == L"--inherit-only") {
    const auto creator = root + L"\\creator-owner-template";
    tree.Create(creator, trusted + L"(A;OICIIO;GA;;;CO)");
    auto directory = OpenAcl(creator);
    RequireAcl(ActualAce(directory->file, WinCreatorOwnerSid, INHERIT_ONLY_ACE, 0),
        "Windows retained the real CreatorOwner inheritance-only mutation template");
    FileAddAccess("creator-owner-template", directory->file, query->file, false);
    VerifyCase("inherit-only-creator-owner", directory->file, private_sid, server_sid, true, true);
    const auto world = root + L"\\world-template";
    tree.Create(world, trusted + L"(A;OICIIO;0x2;;;WD)");
    auto world_directory = OpenAcl(world);
    RequireAcl(ActualAce(world_directory->file, WinWorldSid, INHERIT_ONLY_ACE, 0), "Windows retained World's IO template");
    FileAddAccess("world-template", world_directory->file, query->file, false);
    VerifyCase("inherit-only-world-template", world_directory->file, private_sid, server_sid, true, true);
  }
  if (mode == L"--all" || mode == L"--negative-controls" || mode == L"--inherit-only") {
    const auto path = root + L"\\effective-world-writer";
    tree.Create(path, trusted + L"(A;;0x2;;;WD)");
    auto directory = OpenAcl(path);
    RequireAcl(ActualAce(directory->file, WinWorldSid, 0, INHERIT_ONLY_ACE), "real effective foreign writer exists");
    FileAddAccess("effective-world-writer", directory->file, query->file, true);
    VerifyCase("effective-foreign-writer-denied", directory->file, private_sid, server_sid, true, false);
    const auto parent = root + L"\\inherited-writer", child = parent + L"\\child";
    tree.Create(parent, trusted + L"(A;OICIIO;0x2;;;WD)");
    tree.Create(child, L"O:BAG:BA");  // Explicit trusted owner, parent DACL inherited by Windows.
    auto inherited = OpenAcl(child);
    RequireAcl(ActualAce(inherited->file, WinWorldSid, INHERITED_ACE, INHERIT_ONLY_ACE),
        "Windows materialized the inherited template as an effective child write grant");
    FileAddAccess("effective-inherited-world-writer", inherited->file, query->file, true);
    VerifyCase("effective-inherited-writer-denied", inherited->file, private_sid, server_sid, true, false);
    const auto fake = root + L"\\nearby-service-writer";
    tree.Create(fake, trusted + L"(A;OICI;FA;;;S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478465)");
    auto service = OpenAcl(fake);
    Local expected;
    RequireAcl(ConvertStringSidToSidW(L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478465",
        reinterpret_cast<PSID*>(&expected.data)) && ActualAce(service->file, WinNullSid, 0, INHERIT_ONLY_ACE, expected.data),
        "real DACL retained the nearby fake service's effective mutation ACE");
    VerifyCase("nearby-service-sid-denied", service->file, private_sid, server_sid, true, false);
  }
  if (mode == L"--all" || mode == L"--trusted-installer") {
    const auto path = root + L"\\trusted-installer-writer";
    tree.Create(path, trusted + L"(A;OICI;FA;;;S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464)");
    auto directory = OpenAcl(path);
    Local expected;
    RequireAcl(ConvertStringSidToSidW(L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464",
        reinterpret_cast<PSID*>(&expected.data)) && ActualAce(directory->file, WinNullSid, 0, INHERIT_ONLY_ACE, expected.data),
        "real DACL retained TrustedInstaller's effective mutation ACE");
    VerifyCase("machine-installer-source-writer", directory->file, private_sid, server_sid, true, true);
  }
  std::puts("System-view ACL selected NTFS contract group passed");
  return 0;
} catch (const AclFixtureFailure& failure) {
  std::fprintf(stderr, "System-view ACL fixture: %s (Windows error %lu)\n", failure.what(), failure.code); return 1;
} catch (const std::exception& failure) {
  std::fprintf(stderr, "System-view ACL fixture: %s (Windows error %lu)\n", failure.what(), GetLastError()); return 1;
} catch (const Failure& failure) {
  std::fprintf(stderr, "System-view ACL fixture setup: %lu\n", failure.code); return 1;
}
