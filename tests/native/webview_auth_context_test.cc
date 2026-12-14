// Copyright (C) 2026 The Gesher Authors; All rights reserved.
// Real WebView2/packaged-worker regression, isolated from ordinary applications.
// Seed an enabled Runtime before the native auth owner subscribes. Re-enabling
// cannot replay the lost context; the worker-scoped reset must rediscover it.
// This reproduces the protocol state, not the still-unconfirmed Runtime 131
// trigger seen by FeaturesActivity. Java consent/target checks run separately.
#include "../../compat/webview/webview_host.cc"
#include <cstdlib>

namespace {
using namespace gesher::webview;

void Check(bool okay, const char* message) {
  if (okay) return;
  std::fprintf(stderr, "WebView auth context: %s (Win32 %lu)\n", message, GetLastError());
  std::exit(1);
}

// Only opaque ASCII IDs from the real CDP response are parsed here. The test
// has no page navigation or page-provided JSON; this is not a runtime parser.
std::wstring Id(const std::wstring& json, const wchar_t* key) {
  const auto field = json.find(std::wstring(L"\"") + key + L"\"");
  if (field == std::wstring::npos) return {};
  const auto colon = json.find(L':', field), begin = json.find(L'"', colon);
  if (begin == std::wstring::npos) return {};
  const auto end = json.find(L'"', begin + 1);
  if (end == std::wstring::npos || end - begin > 513) return {};
  auto value = json.substr(begin + 1, end - begin - 1);
  for (wchar_t c : value)
    if (!(c >= L'a' && c <= L'z') && !(c >= L'A' && c <= L'Z') &&
        !(c >= L'0' && c <= L'9') && c != L'-') return {};
  return value;
}

struct Probe final : Listener {
  Host* host = nullptr;
  std::atomic<bool> installed{false}, attached{false}, finished{false}, destroyed{false};
  unsigned contexts = 0;
  bool enable_completed = false, resumed = false;
  std::wstring worker, session;

  bool UsesAuthBroker() const override { return true; }
  bool OnNavigationStarting(const std::wstring&, bool, bool, int64_t) override { return false; }
  void OnResourceRequest(int64_t, const std::wstring&, const std::wstring&,
                         const std::wstring&, int32_t, bool) override {}
  std::wstring OnBridgeCall(const std::wstring&, const std::wstring&,
                            const std::wstring&) override { return L"{}"; }
  void OnDestroyed() override { destroyed = true; }

  void OnEvent(int32_t type, int64_t token, int32_t status, const std::wstring& method,
               const std::wstring& json, const std::wstring& actual_session,
               const std::vector<uint8_t>*) override {
    if (type == kAuthExtension) {
      std::printf("WebView auth context: install-status=%08x exact-extension=%d\n",
          static_cast<unsigned>(status), method == kAuthExtensionId);
      std::fflush(stdout);
      Check(status >= 0 && method == kAuthExtensionId, "install exact packaged worker");
      installed = true;
      return;
    }
    if (type == kFailed) Check(false, "create real WebView host");
    if (type != kAuthBridge) return;
    if (token) Check(status >= 0, "complete real CDP command");
    if (token == 1) {
      const auto url = json.find(L"chrome-extension://njmgmkjdhpmipobhjndpkbpegchdmpge/worker.js");
      if (url == std::wstring::npos) return;
      const auto begin = json.rfind(L'{', url), end = json.find(L'}', url);
      Check(begin != std::wstring::npos && end != std::wstring::npos, "read worker target metadata");
      const auto target = json.substr(begin, end - begin + 1);
      Check(target.find(L"service_worker") != std::wstring::npos, "worker has actual service-worker type");
      worker = Id(target, L"targetId");
      Check(!worker.empty(), "retain exact discovered worker target");
      if (!attached.exchange(true))
        host->AuthCommand(L"", L"Target.attachToTarget",
            L"{\"targetId\":" + JsonString(worker) + L",\"flatten\":true}", 2);
    } else if (token == 2) {
      session = Id(json, L"sessionId");
      Check(!session.empty(), "retain exact real worker session");
      // Fault setup only: the backend has already emitted its initial context
      // before Host::AuthSession admits this opaque session. The production
      // filter correctly refuses to forward that event to an unregistered owner.
      Impl* impl = nullptr;
      for (auto* candidate : g_live) if (candidate->listener == this) impl = candidate;
      Check(impl != nullptr, "retain real native owner");
      Com<ICoreWebView2_11> modern;
      Check(impl->webview.As(IID_ICoreWebView2_11, &modern), "access actual worker CDP session");
      const auto result = modern->CallDevToolsProtocolMethodForSession(session.c_str(), L"Runtime.enable", L"{}",
          GESHER_CALLBACK(ICoreWebView2CallDevToolsProtocolMethodCompletedHandler,
              [this](HRESULT hr, LPCWSTR) -> HRESULT {
                Check(SUCCEEDED(hr) && !contexts, "initial context stays outside an unregistered auth session");
                host->AuthSession(session, worker);
                host->AuthCommand(session, L"Runtime.runIfWaitingForDebugger", L"{}", 7);
                host->AuthCommand(session, L"Runtime.enable", L"{}", 3);
                return S_OK;
              }).get());
      Check(SUCCEEDED(result), "seed actual enabled Runtime state");
    } else if (token == 7) {
      Check(actual_session == session, "resume completes on the admitted worker session");
      resumed = true;
      if (enable_completed && contexts) finished = true;
    } else if (token == 3) {
      Check(!contexts, "idempotent enable does not replay a lost context");
      host->AuthCommand(session, L"Runtime.disable", L"{}", 4);
    } else if (token == 4) {
      host->AuthCommand(session, L"Runtime.enable", L"{}", 5);
    } else if (token == 5) {
      // CDP's context event may be delivered on either side of completion.
      enable_completed = true;
      if (contexts && resumed) finished = true;
    } else if (method == L"Runtime.executionContextCreated") {
      Check(actual_session == session, "context belongs to the exact authenticated worker session");
      Check(json.find(L"chrome-extension://njmgmkjdhpmipobhjndpkbpegchdmpge") != std::wstring::npos,
          "real worker context retains the packaged extension origin");
      ++contexts;
      if (enable_completed && resumed) finished = true;
    }
  }
};
}  // namespace

int main() {
  wchar_t temporary[32768]{};
  const DWORD size = GetTempPathW(32768, temporary);
  Check(size && size < 32768, "locate isolated test profile root");
  Host::Configure(std::wstring(temporary) + L"gesher-auth-context-" +
      std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()), L"");
  Probe probe, second;
  probe.host = Host::Create(&probe, {});
  second.host = Host::Create(&second, {});
  Check(second.host != nullptr, "queue second actual controller during first startup");
  Check(probe.host != nullptr, "admit isolated native host");
  auto deadline = GetTickCount64() + 20000;
  while (!probe.installed && GetTickCount64() < deadline) Sleep(10);
  Check(probe.installed, "install packaged extension within fixture deadline");
  // Android can initialize its Win32 Window class after WebView startup.
  // That production initialization calls this exact API. With an unaware
  // parking window already alive, a late DPI change used to make the second
  // real controller fail ERROR_INVALID_STATE; a mock COM callback cannot
  // reproduce Windows' DPI rules. No process-wide test override is inherited.
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  while (!probe.attached && GetTickCount64() < deadline) {
    probe.host->AuthCommand(L"", L"Target.getTargets", L"{}", 1);
    Sleep(100);
  }
  while (!probe.finished && GetTickCount64() < deadline) Sleep(10);
  Check(probe.finished, "worker-scoped reset rediscovers the real context");
  // Coordinator boundary for this isolated native fixture only. Installed
  // Windowing separately requires the actual Java worker/consent handshake.
  probe.host->AuthReady(true);
  deadline = GetTickCount64() + 20000;
  while (!second.installed && GetTickCount64() < deadline) Sleep(10);
  Check(second.installed, "second real controller survives late Window DPI initialization");
  second.host->Destroy();
  deadline = GetTickCount64() + 10000;
  while (!second.destroyed && GetTickCount64() < deadline) Sleep(10);
  Check(second.destroyed, "retire second actual controller");
  probe.host->Destroy();
  deadline = GetTickCount64() + 10000;
  while (!probe.destroyed && GetTickCount64() < deadline) Sleep(10);
  Check(probe.destroyed && Host::ShutdownIdle(10000) == 1, "retire real WebView and native owner thread");
  std::puts("PASS WebView auth context: real enabled-worker fault, idempotent negative control and scoped Runtime reset");
  std::puts("PASS WebView DPI: two real controllers across late Window DPI initialization");
}
