// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// Test-only stand-in for the slice of <windows.h> that compat/devices/brokered_camera.cc
// and camera_mf.h use, so the camera broker host test also runs on Linux (with
// sanitizers). A HANDLE here is one end of a socketpair standing in for a byte-mode
// named pipe. ReadFile, WriteFile and PeekNamedPipe answer the way the Win32 documentation
// describes for a PIPE_NOWAIT pipe; on Windows the same test uses the real API instead.
#pragma once

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

using BOOL = int;
using BYTE = uint8_t;
using DWORD = uint32_t;
using LONG = int32_t;
using UINT32 = uint32_t;
using UINT64 = uint64_t;
using LONGLONG = int64_t;
using ULONGLONG = uint64_t;
using HRESULT = int32_t;
using HANDLE = void*;
using LPCWSTR = const wchar_t*;
union LARGE_INTEGER {
  LONGLONG QuadPart;
};

#define TRUE 1
#define FALSE 0
#define INVALID_HANDLE_VALUE (reinterpret_cast<HANDLE>(static_cast<intptr_t>(-1)))
#define INFINITE 0xFFFFFFFFu
#define WAIT_OBJECT_0 0u
#define SYNCHRONIZE 0x00100000u
#define TIMER_MODIFY_STATE 0x0002u
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002u
#define PIPE_READMODE_BYTE 0x00000000u
#define PIPE_NOWAIT 0x00000001u

#define ERROR_SUCCESS 0u
#define ERROR_BROKEN_PIPE 109u
#define ERROR_BUSY 170u
#define ERROR_NO_DATA 232u
#define ERROR_INVALID_HANDLE 6u
#define ERROR_REVISION_MISMATCH 1306u

#define SEVERITY_SUCCESS 0
#define SEVERITY_ERROR 1
#define FACILITY_ITF 4
#define FACILITY_WIN32 7
#define MAKE_HRESULT(sev, fac, code) \
  static_cast<HRESULT>((static_cast<uint32_t>(sev) << 31) | (static_cast<uint32_t>(fac) << 16) | \
                       static_cast<uint32_t>(code))
#define SUCCEEDED(hr) (static_cast<HRESULT>(hr) >= 0)
#define FAILED(hr) (static_cast<HRESULT>(hr) < 0)
#define S_OK static_cast<HRESULT>(0)
#define S_FALSE static_cast<HRESULT>(1)
#define E_NOTIMPL static_cast<HRESULT>(0x80004001u)
#define E_ABORT static_cast<HRESULT>(0x80004004u)
#define E_FAIL static_cast<HRESULT>(0x80004005u)
#define E_UNEXPECTED static_cast<HRESULT>(0x8000FFFFu)
#define E_ACCESSDENIED static_cast<HRESULT>(0x80070005u)
#define E_INVALIDARG static_cast<HRESULT>(0x80070057u)

inline HRESULT HRESULT_FROM_WIN32(DWORD error) {
  return error == 0 ? S_OK
                    : static_cast<HRESULT>((error & 0xFFFFu) | (FACILITY_WIN32 << 16) | 0x80000000u);
}

namespace posix_win32 {

inline thread_local DWORD last_error = ERROR_SUCCESS;

inline int Descriptor(HANDLE handle) { return static_cast<int>(reinterpret_cast<intptr_t>(handle)) - 1; }
inline HANDLE FromDescriptor(int fd) { return reinterpret_cast<HANDLE>(static_cast<intptr_t>(fd) + 1); }

// True when the peer closed its end and nothing is left to read.
inline bool PeerGone(int fd) {
  pollfd entry{fd, POLLIN, 0};
  if (poll(&entry, 1, 0) <= 0) return false;
  if (!(entry.revents & (POLLHUP | POLLIN))) return false;
  char byte;
  return recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT) == 0;
}

}  // namespace posix_win32

inline DWORD GetLastError() { return posix_win32::last_error; }

inline ULONGLONG GetTickCount64() {
  timespec now{};
  clock_gettime(CLOCK_MONOTONIC, &now);
  return static_cast<ULONGLONG>(now.tv_sec) * 1000 + static_cast<ULONGLONG>(now.tv_nsec) / 1000000;
}

inline void Sleep(DWORD milliseconds) {
  timespec delay{static_cast<time_t>(milliseconds / 1000),
                 static_cast<long>(milliseconds % 1000) * 1000000};
  nanosleep(&delay, nullptr);
}

// No waitable timers: brokered_camera.cc then falls back to Sleep.
inline HANDLE CreateWaitableTimerExW(void*, LPCWSTR, DWORD, DWORD) { return nullptr; }
inline BOOL SetWaitableTimer(HANDLE, const LARGE_INTEGER*, LONG, void*, void*, BOOL) { return FALSE; }
inline DWORD WaitForSingleObject(HANDLE, DWORD) { return 0xFFFFFFFFu; }

inline BOOL CloseHandle(HANDLE handle) {
  return close(posix_win32::Descriptor(handle)) == 0 ? TRUE : FALSE;
}

inline BOOL SetNamedPipeHandleState(HANDLE pipe, DWORD* mode, DWORD*, DWORD*) {
  const int fd = posix_win32::Descriptor(pipe);
  const int flags = fcntl(fd, F_GETFL);
  if (flags < 0) return FALSE;
  const bool nowait = mode && (*mode & PIPE_NOWAIT);
  return fcntl(fd, F_SETFL, nowait ? flags | O_NONBLOCK : flags & ~O_NONBLOCK) == 0 ? TRUE : FALSE;
}

// PIPE_NOWAIT: no data is FALSE with ERROR_NO_DATA; a closed peer ERROR_BROKEN_PIPE.
inline BOOL ReadFile(HANDLE pipe, void* buffer, DWORD size, DWORD* read, void*) {
  *read = 0;
  const ssize_t got = recv(posix_win32::Descriptor(pipe), buffer, size, 0);
  if (got > 0) {
    *read = static_cast<DWORD>(got);
    return TRUE;
  }
  posix_win32::last_error =
      got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) ? ERROR_NO_DATA : ERROR_BROKEN_PIPE;
  return FALSE;
}

// PIPE_NOWAIT: a full buffer is TRUE with fewer bytes written; a closed peer is FALSE with
// ERROR_NO_DATA ("The pipe is being closed").
inline BOOL WriteFile(HANDLE pipe, const void* buffer, DWORD size, DWORD* written, void*) {
  *written = 0;
  const ssize_t put = send(posix_win32::Descriptor(pipe), buffer, size, MSG_NOSIGNAL);
  if (put >= 0) {
    *written = static_cast<DWORD>(put);
    return TRUE;
  }
  if (errno == EAGAIN || errno == EWOULDBLOCK) return TRUE;
  posix_win32::last_error = ERROR_NO_DATA;
  return FALSE;
}

inline BOOL PeekNamedPipe(HANDLE pipe, void*, DWORD, DWORD*, DWORD* available, DWORD*) {
  const int fd = posix_win32::Descriptor(pipe);
  int pending = 0;
  if (ioctl(fd, FIONREAD, &pending) != 0) return FALSE;
  if (pending == 0 && posix_win32::PeerGone(fd)) {
    posix_win32::last_error = ERROR_BROKEN_PIPE;
    return FALSE;
  }
  if (available) *available = static_cast<DWORD>(pending);
  return TRUE;
}
