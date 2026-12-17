// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// The private system server's capture-policy channel (binder_wire.h's
// kOpenCapturePolicy). The private system server runs in an AppContainer,
// which may not create a named pipe, so binderd creates the private duplex
// pipe (binder_launch::PrivatePipe: the same DACL and label as before), keeps
// the client end it writes requests to, and duplicates the overlapped server
// end into the authenticated system server process only. A handle offered
// and not acknowledged is taken back (closed in the target). No name is
// published and no access is added: the two ends belong to the same two
// processes as when the system server created the pipe itself.
#pragma once

#include <windows.h>

namespace gesher::capture_policy_channel {

inline bool IsPipeEnd(HANDLE handle, bool server) {
  DWORD flags = 0;
  return handle != nullptr && handle != INVALID_HANDLE_VALUE && GetFileType(handle) == FILE_TYPE_PIPE &&
         GetNamedPipeInfo(handle, &flags, nullptr, nullptr, nullptr) &&
         !(flags & PIPE_TYPE_MESSAGE) && ((flags & PIPE_SERVER_END) != 0) == server;
}

// The end the system server serves policy questions on.
inline bool IsServerEnd(HANDLE handle) { return IsPipeEnd(handle, true); }

// The end binderd writes policy questions to.
inline bool IsBrokerEnd(HANDLE handle) { return IsPipeEnd(handle, false); }

// Duplicates `server_end` into `target` (a process handle with
// PROCESS_DUP_HANDLE) with the same access. ERROR_SUCCESS or the Windows error.
inline DWORD Offer(HANDLE target, HANDLE server_end, HANDLE* offered) {
  *offered = nullptr;
  if (!IsServerEnd(server_end)) return ERROR_INVALID_HANDLE;
  return DuplicateHandle(GetCurrentProcess(), server_end, target, offered, 0, FALSE,
                         DUPLICATE_SAME_ACCESS) ? ERROR_SUCCESS : GetLastError();
}

// Closes an offered handle in `target` that its process did not acknowledge.
inline void Reclaim(HANDLE target, HANDLE offered) {
  HANDLE recovered = nullptr;
  if (offered != nullptr && DuplicateHandle(target, offered, GetCurrentProcess(), &recovered, 0, FALSE,
                                            DUPLICATE_CLOSE_SOURCE | DUPLICATE_SAME_ACCESS)) {
    CloseHandle(recovered);
  }
}

}  // namespace gesher::capture_policy_channel
