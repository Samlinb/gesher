// Trusted process bootstrap for Android external-storage authorization.
#pragma once

#include <string>
#include <string_view>

namespace gesher {

// Call before ART/ELF application code or constructors can change environ.
// The immutable identity is shared by all gesher_posix copies in the process.
void InitializeExternalStoragePolicy();

// App aliases and policy checks use the same frozen launch data directory.
// System tools without an app identity retain their ordinary environment.
std::wstring ExternalStorageDataRoot();

// App aliases and policy checks use the same frozen launch user profile.
// System tools without an app identity retain their ordinary environment.
std::wstring ExternalStorageUserProfile();

// An application's ProcessBuilder/exec environment cannot change the child's
// storage identity. A trusted system process can still launch new identities.
std::wstring ExternalStorageChildEnvironment(const wchar_t* environment);

// True when the PC storage setting is on and `volume` ("USER", or an upper-case
// drive letter listed in pc_drives) is exposed as /storage/PC-<volume>.
bool PcStorageVolumeExposed(std::string_view volume);

// Records that `windows_path` was mapped from a /storage/PC-* path on this
// thread: the next policy check of that name applies the PC storage rules
// (docs/pc-storage.md). Other paths keep the ordinary policy.
void NotePcStorageMapping(const std::wstring& windows_path);
bool HasPcStorageMapping(const std::wstring& windows_path);

// Records that `windows_path` was just mapped from a path other than
// /storage/PC-*: a stale PC mapping of the same name no longer applies.
void ForgetPcStorageMapping(const std::wstring& windows_path);

// Returns true if `canon_path` is a blocked Windows/PC system path or
// internal $ANDROID_DATA path that applications may never access.
bool IsBlockedPcSystemPath(const std::wstring& canon_path, const std::wstring& data_root);
bool IsBlockedPcSystemPath(const std::wstring& canon_path, const std::wstring& data_root,
                           const std::wstring& user_profile);

}  // namespace gesher
