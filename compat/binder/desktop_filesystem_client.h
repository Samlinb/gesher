// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include "desktop_filesystem_wire.h"
#include "launch_channel.h"
#include "protected_bootstrap.h"
#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <thread>
namespace gesher::binder {
inline DWORD DesktopFilesystem(ProtectedBootstrap &authority,
                               std::mutex &authority_lock, uint32_t operation,
                               const std::vector<std::wstring> &args,
                               uint32_t flags, HANDLE *file,
                               std::vector<std::wstring> *strings,
                               std::function<bool()> active = {}) try {
  namespace fs = desktop_filesystem_wire;
  namespace media = desktop_media_wire;
  if (!file || *file || !strings || args.size() > fs::kMaxArguments ||
      operation < fs::kStat || operation > fs::kLocationFix)
    return ERROR_INVALID_PARAMETER;
  size_t units = 0;
  for (const auto &arg : args) {
    units += arg.size();
    if (units > fs::kMaxUnits || arg.find(L'\0') != arg.npos)
      return ERROR_INVALID_PARAMETER;
  }
  struct Connection {
    binder_peer::OwnedHandle data, policy, helper;
  };
  // A location fix can wait for a sensor. Keep both file operations and
  // fresh permission checks independent of that wait.
  static std::timed_mutex cache_locks[3];
  static std::unique_ptr<Connection> caches[3];
  const size_t slot = operation == fs::kLocationFix ? 2 : operation == fs::kLocationStatus ? 1 : 0;
  auto &cache_lock = cache_locks[slot];
  auto &cached = caches[slot];
  const bool interactive = operation == fs::kPick || operation == fs::kFrame;
  std::unique_lock serialized(cache_lock, std::defer_lock);
  std::unique_ptr<Connection> transient;
  if (slot) {
    if (!serialized.try_lock_for(std::chrono::milliseconds(500)))
      return ERROR_BUSY;
  } else if (!interactive)
    serialized.lock();
  auto &connection = interactive ? transient : cached;
  if (connection &&
      WaitForSingleObject(connection->helper.get(), 0) != WAIT_TIMEOUT)
    connection.reset();
  bool completed = false;
  // An interrupted exchange is never reused/replayed: a mutation may already
  // have happened even when the result could not be received.
  struct Retire {
    std::unique_ptr<Connection> &connection;
    bool &completed;
    ~Retire() {
      if (!completed)
        connection.reset();
    }
  } retire{connection, completed};
  if (!connection) {
    connection = std::make_unique<Connection>();
    auto &data = connection->data;
    auto &policy = connection->policy;
    binder_peer::OwnedHandle data_child, policy_child;
    if (!binder_launch::PrivatePipe(&data, &data_child) ||
        !binder_launch::PrivatePipe(&policy, &policy_child))
      return GetLastError();
    DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
    if (!SetNamedPipeHandleState(data.get(), &mode, nullptr, nullptr) ||
        !SetNamedPipeHandleState(policy.get(), &mode, nullptr, nullptr))
      return GetLastError();
    media::Request launch;
    launch.kind = media::Kind::kFilesystem;
    launch.data_handle = reinterpret_cast<uintptr_t>(data_child.get());
    launch.policy_handle = reinterpret_cast<uintptr_t>(policy_child.get());
    HANDLE raw = nullptr;
    DWORD status = 0;
    {
      std::lock_guard lock(authority_lock);
      status = authority.StartDesktopMedia(launch, &raw);
    }
    if (status)
      return status;
    connection->helper.reset(raw);
    data_child.reset();
    policy_child.reset();
  }
  auto &data = connection->data;
  auto &policy = connection->policy;
  auto &helper = connection->helper;
  DWORD status = ERROR_SUCCESS;
  std::atomic<bool> finished{false};
  std::thread callbacks([&] {
    while (!finished.load()) {
      DWORD available = 0;
      if (!PeekNamedPipe(policy.get(), nullptr, 0, nullptr, &available,
                         nullptr))
        break;
      if (available < sizeof(media::Policy)) {
        Sleep(2);
        continue;
      }
      media::Policy query{};
      const auto deadline = GetTickCount64() + 1500;
      if (!binder_launch::Transfer(policy.get(), &query, sizeof(query), false,
                                   deadline) ||
          query.magic != media::kMagic || query.check != media::Check::kLive)
        break;
      uint32_t live = (!active || active()) ? 1 : 0;
      if (!binder_launch::Transfer(policy.get(), &live, sizeof(live), true,
                                   deadline) ||
          !live)
        break;
    }
  });
  struct Join {
    std::atomic<bool> &finished;
    std::thread &worker;
    ~Join() {
      finished.store(true);
      worker.join();
    }
  } join{finished, callbacks};
  const auto location_deadline = GetTickCount64() + (slot == 2 ? 35000 : 5000);
  const auto transfer = [&](void *bytes, DWORD size, bool writing) {
    if (interactive && !writing) {
      auto *cursor = static_cast<BYTE *>(bytes);
      while (size) {
        if ((active && !active()) ||
            WaitForSingleObject(helper.get(), 0) != WAIT_TIMEOUT)
          return false;
        DWORD moved = 0;
        const BOOL read = ReadFile(data.get(), cursor, size, &moved, nullptr);
        if (read && moved) {
          cursor += moved;
          size -= moved;
        } else if (!read && GetLastError() != ERROR_NO_DATA)
          return false;
        else
          Sleep(2);
      }
      return true;
    }
    const auto deadline = slot ? location_deadline : GetTickCount64() + 300000;
    return binder_launch::Transfer(data.get(), bytes, size, writing, deadline);
  };
  fs::Request request;
  request.operation = operation;
  request.flags = flags;
  request.count = static_cast<uint32_t>(args.size());
  if (!transfer(&request, sizeof(request), true))
    return ERROR_BROKEN_PIPE;
  for (const auto &arg : args) {
    uint32_t count = static_cast<uint32_t>(arg.size());
    if (!transfer(&count, sizeof(count), true) ||
        !transfer(const_cast<wchar_t *>(arg.data()), count * sizeof(wchar_t),
                  true))
      return ERROR_BROKEN_PIPE;
  }
  fs::Reply reply;
  if (!transfer(&reply, sizeof(reply), false))
    return ERROR_BROKEN_PIPE;
  if (reply.magic != fs::kMagic || reply.version != fs::kVersion ||
      reply.count > fs::kMaxStrings || reply.file > INTPTR_MAX ||
      (reply.status && (reply.file || reply.count)))
    return ERROR_INVALID_DATA;
  strings->clear();
  units = 0;
  for (uint32_t i = 0; i < reply.count; ++i) {
    uint32_t count = 0;
    if (!transfer(&count, sizeof(count), false) || count > fs::kMaxUnits ||
        units + count > fs::kMaxReplyUnits)
      return ERROR_INVALID_DATA;
    units += count;
    std::wstring value(count, L'\0');
    if (!transfer(value.data(), count * sizeof(wchar_t), false) ||
        value.find(L'\0') != value.npos)
      return ERROR_INVALID_DATA;
    strings->push_back(std::move(value));
  }
  if (reply.file) {
    media::Request redeem;
    redeem.kind = media::Kind::kRedeemFilesystemHandle;
    redeem.data_handle = reinterpret_cast<uintptr_t>(helper.get());
    redeem.policy_handle = reply.file;
    {
      std::lock_guard lock(authority_lock);
      status = authority.StartDesktopMedia(redeem, file);
    }
    if (status)
      return status;
  }
  fs::Ack ack;
  if (!transfer(&ack, sizeof(ack), true)) {
    if (*file) {
      CloseHandle(*file);
      *file = nullptr;
    }
    return ERROR_BROKEN_PIPE;
  }
  completed = true;
  return reply.status;
} catch (const std::bad_alloc &) {
  return ERROR_NOT_ENOUGH_MEMORY;
} catch (const std::system_error &) {
  return ERROR_NO_SYSTEM_RESOURCES;
}
} // namespace gesher::binder
