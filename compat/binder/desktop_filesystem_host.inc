// Fixed desktop-file operations are available only to the exact private server.
void ServeDesktopFilesystem(HANDLE pipe, In in) {
  const auto caller = AuthenticateBroker(pipe);
  const auto finish = [&](DWORD status) {
    WireReply reply; reply.Put<uint32_t>(status); reply.Put<uint32_t>(0); reply.Put<uint64_t>(0);
    WriteMessage(pipe, reply);
  };
#if defined(GESHER_PROTECTED_BINDER) && defined(GESHER_RECORD_LOCK_BROKER)
  if (!caller || caller->role != peer::Role::kSystemServer || !LiveBroker(caller) || !g_desktop_media)
    return finish(ERROR_ACCESS_DENIED);
  HandleDeliveryBudget budget(caller->generation);
  if (!budget.active) return finish(ERROR_NOT_ENOUGH_QUOTA);
  uint32_t version = 0, op = 0, flags = 0, count = 0;
  if (!in.Get(&version) || version != wire::kVersion || !in.Get(&op) || !in.Get(&flags) || !in.Get(&count) ||
      count > 16 || static_cast<size_t>(in.end - in.p) > 65536) return finish(ERROR_INVALID_DATA);
  std::vector<std::wstring> arguments;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t units = 0; if (!in.Get(&units) || units > 32768) return finish(ERROR_INVALID_DATA);
    std::wstring value(units, L'\0');
    if (!in.Read(value.data(), units * sizeof(wchar_t)) || value.find(L'\0') != value.npos) return finish(ERROR_INVALID_DATA);
    arguments.push_back(std::move(value));
  }
  if (in.p != in.end) return finish(ERROR_INVALID_DATA);
  const auto live = [&] { DWORD bytes = 0; return LiveBroker(caller) && PeekNamedPipe(pipe, nullptr, 0, nullptr, &bytes, nullptr); };
  HANDLE raw = nullptr; std::vector<std::wstring> values;
  const DWORD status = gesher::binder::DesktopFilesystem(*g_desktop_media, g_desktop_media_lock,
      op, arguments, flags, &raw, &values, live);
  peer::OwnedHandle file(raw);
  if (status) return finish(status);
  if (!live() || values.size() > 65536) return finish(ERROR_CANCELLED);
  HANDLE offered = nullptr;
  if (file && !DuplicateHandle(GetCurrentProcess(), file.get(), caller->process.get(), &offered, 0, FALSE, DUPLICATE_SAME_ACCESS))
    return finish(GetLastError());
  struct Pending {
    HANDLE process, value;
    ~Pending() { HANDLE local = nullptr; if (value && DuplicateHandle(process, value, GetCurrentProcess(), &local,
        0, FALSE, DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE)) CloseHandle(local); }
  } pending{caller->process.get(), offered};
  WireReply reply; reply.Put<uint32_t>(0); reply.Put<uint32_t>(static_cast<uint32_t>(values.size()));
  reply.Put<uint64_t>(reinterpret_cast<uintptr_t>(offered));
  for (const auto& value : values) {
    if (value.size() > 32768 || reply.bytes.size() + value.size() * sizeof(wchar_t) + 4 > 32 * 1024 * 1024)
      return finish(ERROR_BUFFER_OVERFLOW);
    reply.Put<uint32_t>(static_cast<uint32_t>(value.size())); reply.Write(value.data(), value.size() * sizeof(wchar_t));
  }
  if (!WriteMessage(pipe, reply) || !WaitRecordClient(pipe, true) || AuthenticateBroker(pipe) != caller) return;
  if (!ReplyRecordLock(pipe, 0)) return;
  // The receiver captured its own independent reference before acknowledging.
  // This original offer is always ours to retire, including receipt failures.
  WaitRecordClient(pipe, false);
#else
  (void)in; (void)caller; finish(ERROR_ACCESS_DENIED);
#endif
}
