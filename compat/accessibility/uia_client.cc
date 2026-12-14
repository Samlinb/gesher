// Gesher: WebView2's UI Automation tree for Android's accessibility (ADR
// 0058): com.gesher.app.accessibility.UiaClient's natives. A WebView's
// AccessibilityNodeProvider (GesherWebViewProvider) shows the page's
// accessibility nodes as virtual views; they are read here, as a UIA client,
// from the WebView2 window (its container's subtree: Chromium's UIA tree of
// the page) and acted on (Invoke, Toggle, SetFocus, SetValue, ScrollIntoView).
//
// UIA client calls run on a thread of their own (an MTA), never on the app's
// threads: the app's UI thread waits (bounded) for the answer, and nothing
// UIA does there can call back into a thread that waits.

#undef WIN32_LEAN_AND_MEAN
#undef NOGDI
#include <windows.h>
#include <ole2.h>
#include <oleauto.h>
#include <oleacc.h>
#include <servprov.h>
#include <uiautomation.h>

#include <chrono>
#include <atomic>
#include <cstdio>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <jni.h>
#include <nativehelper/jni_macros.h>

namespace {

// --- The UIA thread -----------------------------------------------------------

std::mutex g_mutex;
std::condition_variable g_cv;
std::deque<std::function<void()>> g_jobs;
bool g_started = false;
IUIAutomation* g_uia = nullptr;  // the UIA thread's
std::atomic<const char*> g_phase{"starting"};

DWORD WINAPI UiaMain(void*) {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  // Gesher requires Windows 10. Use its modern proxy providers rather than
  // CUIAutomation's compatibility proxies for pre-Windows-8 controls.
  const CLSID clsid = {0xe22ad333, 0xb25f, 0x460c, {0x83, 0xd0, 0x05, 0x81, 0x10, 0x73, 0x95, 0xc9}};
  CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, __uuidof(IUIAutomation),
                   reinterpret_cast<void**>(&g_uia));
  while (true) {
    std::function<void()> job;
    {
      std::unique_lock<std::mutex> lock(g_mutex);
      g_cv.wait(lock, [] { return !g_jobs.empty(); });
      job = std::move(g_jobs.front());
      g_jobs.pop_front();
    }
    job();
  }
  return 0;
}

// Runs fn on the UIA thread, waiting up to timeout_ms. A timed-out fn can still
// finish, but must not publish a snapshot its caller never received. Completion
// and timeout arbitrate under the same mutex; cleanup always runs on the UIA
// thread, outside that mutex (COM Release must not extend the caller's wait).
// With skip_abandoned, a job whose caller gave up before it started does not run
// at all (only its cleanup): a snapshot nobody receives is pure cost, and on a
// slow provider (WebView2 enabling its accessibility) running each abandoned
// traversal in turn delays every later request. Actions keep running late: the
// AccessibilityNodeProvider already answered Android that it accepted them.
bool RunOnUiaThread(std::function<void()> fn, DWORD timeout_ms,
                    std::function<void()> completed = {}, std::function<void()> cleanup = {},
                    bool skip_abandoned = false) {
  struct Done {
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    bool abandoned = false;
  };
  auto done = std::make_shared<Done>();
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_started) {
      g_started = true;
      HANDLE t = CreateThread(nullptr, 0, UiaMain, nullptr, 0, nullptr);
      if (t != nullptr) CloseHandle(t);
    }
    g_jobs.push_back([fn, done, completed, cleanup, skip_abandoned] {
      bool abandoned = false;
      if (skip_abandoned) {
        std::lock_guard<std::mutex> l(done->m);
        abandoned = done->abandoned;
      }
      if (abandoned) {
        if (cleanup) cleanup();
        return;
      }
      fn();
      {
        std::lock_guard<std::mutex> l(done->m);
        if (!done->abandoned) {
          if (completed) completed();
          done->done = true;
        }
      }
      done->cv.notify_all();
      if (cleanup) cleanup();
    });
  }
  g_cv.notify_all();
  std::unique_lock<std::mutex> lock(done->m);
  if (done->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return done->done; })) {
    return true;
  }
  done->abandoned = true;
  return false;
}

// --- Snapshots --------------------------------------------------------------------

template <typename T> struct UiaRelease {
  void operator()(T* value) const { if (value != nullptr) value->Release(); }
};
template <typename T> using UiaPtr = std::unique_ptr<T, UiaRelease<T>>;

// Keep the current and previous snapshot of each live window: another WebView
// or a refresh must not invalidate an action queued against a displayed node.
struct Elements {
  HWND hwnd = nullptr;
  std::vector<UiaPtr<IUIAutomationElement>> nodes;
};
std::map<int, Elements> g_elements;
int g_generation = 0;

void ReleaseElements(HWND refreshing) {
  int newest = 0, previous = 0;
  for (auto it = g_elements.rbegin(); it != g_elements.rend(); ++it) {
    if (it->second.hwnd == refreshing) {
      if (newest == 0) newest = it->first;
      else { previous = it->first; break; }
    }
  }
  for (auto it = g_elements.begin(); it != g_elements.end();) {
    if (!IsWindow(it->second.hwnd) ||
        (it->second.hwnd == refreshing && it->first != newest && it->first != previous)) {
      it = g_elements.erase(it);
    } else {
      ++it;
    }
  }
}

std::wstring Clean(BSTR b) {
  std::wstring s = b != nullptr ? std::wstring(b, SysStringLen(b)) : std::wstring();
  for (wchar_t& c : s) {
    if (c == L'\t' || c == L'\n' || c == L'\r') c = L' ';
  }
  return s;
}

bool CachedBool(IUIAutomationElement* e, PROPERTYID id) {
  VARIANT v;
  VariantInit(&v);
  bool on = SUCCEEDED(e->GetCachedPropertyValue(id, &v)) && v.vt == VT_BOOL && v.boolVal;
  VariantClear(&v);
  return on;
}

struct CachedObservation {
  HRESULT status = E_PENDING;
  VARTYPE type = VT_EMPTY;
};

int CachedInt(IUIAutomationElement* e, PROPERTYID id, int fallback,
              CachedObservation* observation = nullptr) {
  VARIANT v;
  VariantInit(&v);
  int out = fallback;
  const HRESULT status = e->GetCachedPropertyValue(id, &v);
  if (observation != nullptr) *observation = {status, v.vt};
  if (SUCCEEDED(status) && v.vt == VT_I4) out = v.lVal;
  VariantClear(&v);
  return out;
}

std::wstring CachedString(IUIAutomationElement* e, PROPERTYID id,
                          CachedObservation* observation = nullptr) {
  VARIANT v;
  VariantInit(&v);
  std::wstring out;
  const HRESULT status = e->GetCachedPropertyValue(id, &v);
  if (observation != nullptr) *observation = {status, v.vt};
  if (SUCCEEDED(status) && v.vt == VT_BSTR) out = Clean(v.bstrVal);
  VariantClear(&v);
  return out;
}

// A lowbox UIA client can be routed through the MSAA proxy even when the
// original server also implements UIA. Read the *same* native object's extra
// semantics; never infer roles from its text or generic MSAA control type.
// QueryService(IAccessible, ...) is Chromium's native interface service.
// Child-ID objects must not accidentally acquire their parent's heading role.
bool NativeHeading(IUIAutomationElement* element, std::wstring* name) {
  static unsigned receipts = 0;  // The UIA thread only; no page content.
  const auto unavailable = [&](const char* phase, HRESULT status, int child = -1) {
    if (receipts++ < 64) std::fprintf(stderr,
        "gesher-a11y: native semantics unavailable pid=%lu phase=%s hr=0x%08x child=%d\n",
        GetCurrentProcessId(), phase, static_cast<unsigned>(status), child);
    return false;
  };
  IUIAutomationLegacyIAccessiblePattern* raw_pattern = nullptr;
  HRESULT status = element->GetCurrentPatternAs(UIA_LegacyIAccessiblePatternId,
      __uuidof(IUIAutomationLegacyIAccessiblePattern), reinterpret_cast<void**>(&raw_pattern));
  UiaPtr<IUIAutomationLegacyIAccessiblePattern> pattern(raw_pattern);
  if (FAILED(status) || !pattern) return unavailable("legacy-pattern", status);
  int child = -1;
  status = pattern->get_CurrentChildId(&child);
  if (FAILED(status)) return unavailable("legacy-child", status, child);
  IAccessible* raw_accessible = nullptr;
  status = pattern->GetIAccessible(&raw_accessible);
  UiaPtr<IAccessible> accessible(raw_accessible);
  if (FAILED(status) || !accessible) return unavailable("legacy-accessible", status, child);
  if (child != CHILDID_SELF) {
    VARIANT id;
    VariantInit(&id);
    id.vt = VT_I4;
    id.lVal = child;
    IDispatch* raw_child = nullptr;
    status = accessible->get_accChild(id, &raw_child);
    UiaPtr<IDispatch> dispatch(raw_child);
    if (FAILED(status) || !dispatch) return unavailable("legacy-child-object", status, child);
    raw_accessible = nullptr;
    status = dispatch->QueryInterface(__uuidof(IAccessible), reinterpret_cast<void**>(&raw_accessible));
    accessible.reset(raw_accessible);
    if (FAILED(status) || !accessible) return unavailable("legacy-child-accessible", status, child);
  }
  IRawElementProviderSimple* raw_provider = nullptr;
  status = accessible->QueryInterface(__uuidof(IRawElementProviderSimple), reinterpret_cast<void**>(&raw_provider));
  UiaPtr<IRawElementProviderSimple> provider(raw_provider);
  if (FAILED(status) || !provider) {
    IServiceProvider* raw_services = nullptr;
    status = accessible->QueryInterface(__uuidof(IServiceProvider), reinterpret_cast<void**>(&raw_services));
    UiaPtr<IServiceProvider> services(raw_services);
    if (SUCCEEDED(status) && services) {
      raw_provider = nullptr;
      status = services->QueryService(__uuidof(IAccessible), __uuidof(IRawElementProviderSimple),
          reinterpret_cast<void**>(&raw_provider));
      provider.reset(raw_provider);
    }
  }
  bool heading = false;
  HRESULT heading_status = E_PENDING, aria_status = E_PENDING;
  if (SUCCEEDED(status) && provider) {
    VARIANT value;
    VariantInit(&value);
    heading_status = provider->GetPropertyValue(UIA_HeadingLevelPropertyId, &value);
    heading = SUCCEEDED(heading_status) && value.vt == VT_I4 && value.lVal >= 80051 && value.lVal <= 80059;
    VariantClear(&value);
    if (!heading) {
      VariantInit(&value);
      aria_status = provider->GetPropertyValue(UIA_AriaRolePropertyId, &value);
      heading = SUCCEEDED(aria_status) && value.vt == VT_BSTR && Clean(value.bstrVal) == L"heading";
      VariantClear(&value);
    }
    if (heading) {
      VariantInit(&value);
      if (SUCCEEDED(provider->GetPropertyValue(UIA_NamePropertyId, &value)) && value.vt == VT_BSTR) {
        *name = Clean(value.bstrVal);
      }
      VariantClear(&value);
    }
  }
  if (receipts++ < 64) std::fprintf(stderr,
      "gesher-a11y: native semantics pid=%lu query-hr=0x%08x heading-hr=0x%08x aria-hr=0x%08x heading=%d name-length=%llu\n",
      GetCurrentProcessId(), static_cast<unsigned>(status), static_cast<unsigned>(heading_status),
      static_cast<unsigned>(aria_status), heading, static_cast<unsigned long long>(name->size()));
  return heading;
}

bool DiagnosticAsciiMatch(const std::wstring& text, const wchar_t* word, bool contains = false) {
  const size_t size = std::char_traits<wchar_t>::length(word);
  if (text.size() < size || (!contains && text.size() != size)) return false;
  const auto lower = [](wchar_t c) { return c >= L'A' && c <= L'Z' ? c + (L'a' - L'A') : c; };
  for (size_t at = 0; at <= (contains ? text.size() - size : 0); ++at) {
    size_t i = 0;
    while (i < size && lower(text[at + i]) == lower(word[i])) ++i;
    if (i == size) return true;
  }
  return false;
}

// Node flags, as uia_bridge.cc's (and UiaClient.java's).
enum : uint32_t {
  kEnabled = 1, kFocusable = 2, kFocused = 4, kClickable = 8, kCheckable = 16, kChecked = 32,
  kEditable = 64, kPassword = 128, kVisible = 256, kScrollable = 512, kHeading = 1024,
  kSelected = 2048,
};

// An unavailable UIA provider is not an empty tree. Keep every reference local
// until the traversal succeeds, including children not yet visited when a
// sibling/descendant query fails or the node budget is reached.
HRESULT Children(IUIAutomationTreeWalker* walker, IUIAutomationCacheRequest* cache,
                 IUIAutomationElement* parent,
                 std::vector<UiaPtr<IUIAutomationElement>>& children) {
  IUIAutomationElement* raw = nullptr;
  g_phase.store("GetFirstChildElementBuildCache");
  HRESULT hr = walker->GetFirstChildElementBuildCache(parent, cache, &raw);
  UiaPtr<IUIAutomationElement> child(raw);
  if (FAILED(hr)) return hr;
  while (child != nullptr) {
    raw = nullptr;
    g_phase.store("GetNextSiblingElementBuildCache");
    hr = walker->GetNextSiblingElementBuildCache(child.get(), cache, &raw);
    UiaPtr<IUIAutomationElement> next(raw);
    if (FAILED(hr)) return hr;
    children.push_back(std::move(child));
    child = std::move(next);
  }
  return S_OK;
}

// "gen\t<n>" then per element:
// "id\tparent\tcontrolType\tname\tvalue\tl t r b\tflags\tautomationId\thelp"
// (screen coordinates; parent -1 for the top level).
struct PendingSnapshot {
  Elements elements;
  std::wstring text;
};

std::unique_ptr<PendingSnapshot> Snapshot(HWND hwnd, int max_nodes) {
  static unsigned diagnostic_count = 0;  // Only accessed on the UIA thread.
  g_phase.store("snapshot setup");
  auto failed = [hwnd](HRESULT hr) {
    std::fprintf(stderr, "gesher-a11y: UIA snapshot of %p failed at %s (0x%08x)\n",
                 static_cast<void*>(hwnd), g_phase.load(), static_cast<unsigned>(hr));
    g_phase.store("idle");
    return nullptr;
  };
  auto snapshot = std::make_unique<PendingSnapshot>();
  snapshot->elements.hwnd = hwnd;
  auto& elements = snapshot->elements.nodes;
  auto& out = snapshot->text;
  if (g_uia == nullptr) return failed(E_UNEXPECTED);
  IUIAutomationCacheRequest* raw_cache = nullptr;
  g_phase.store("CreateCacheRequest");
  HRESULT hr = g_uia->CreateCacheRequest(&raw_cache);
  UiaPtr<IUIAutomationCacheRequest> cache(raw_cache);
  if (FAILED(hr) || cache == nullptr) return failed(FAILED(hr) ? hr : E_UNEXPECTED);
  const PROPERTYID props[] = {
      UIA_NamePropertyId, UIA_ControlTypePropertyId, UIA_BoundingRectanglePropertyId,
      UIA_IsEnabledPropertyId, UIA_HasKeyboardFocusPropertyId, UIA_IsKeyboardFocusablePropertyId,
      UIA_IsPasswordPropertyId, UIA_AutomationIdPropertyId, UIA_HelpTextPropertyId,
      UIA_IsOffscreenPropertyId, UIA_IsInvokePatternAvailablePropertyId,
      UIA_IsTogglePatternAvailablePropertyId, UIA_ToggleToggleStatePropertyId,
      UIA_IsValuePatternAvailablePropertyId, UIA_ValueValuePropertyId,
      UIA_ValueIsReadOnlyPropertyId, UIA_HeadingLevelPropertyId,
      UIA_AriaRolePropertyId, UIA_IsLegacyIAccessiblePatternAvailablePropertyId,
      UIA_LegacyIAccessibleRolePropertyId,
      UIA_IsScrollPatternAvailablePropertyId, UIA_SelectionItemIsSelectedPropertyId,
  };
  g_phase.store("AddProperty");
  for (PROPERTYID p : props) {
    hr = cache->AddProperty(p);
    if (FAILED(hr)) return failed(hr);
  }
  // These diagnostics distinguish native UIA, MSAA proxies and our Android
  // bridge. Their strings never leave this function. Once the finite receipt
  // budget is spent, stop requesting these additional cached properties.
  bool provider_diagnostics = diagnostic_count < 64;
  HRESULT provider_cache_status = S_OK;
  if (provider_diagnostics) {
    for (PROPERTYID p : {UIA_FrameworkIdPropertyId, UIA_ProviderDescriptionPropertyId,
                        UIA_ProcessIdPropertyId, UIA_NativeWindowHandlePropertyId}) {
      provider_cache_status = cache->AddProperty(p);
      if (FAILED(provider_cache_status)) { provider_diagnostics = false; break; }
    }
  }
  IUIAutomationTreeWalker* raw_walker = nullptr;
  // Android's virtual tree includes static content as well as interactive
  // controls. Preserve native provider nodes that the control-view filter can
  // remove; the existing node/depth/query bounds still apply to the full tree.
  g_phase.store("get_RawViewWalker");
  hr = g_uia->get_RawViewWalker(&raw_walker);
  UiaPtr<IUIAutomationTreeWalker> walker(raw_walker);
  if (FAILED(hr) || walker == nullptr) return failed(FAILED(hr) ? hr : E_UNEXPECTED);
  IUIAutomationElement* raw_root = nullptr;
  g_phase.store("ElementFromHandleBuildCache");
  hr = g_uia->ElementFromHandleBuildCache(hwnd, cache.get(), &raw_root);
  UiaPtr<IUIAutomationElement> root(raw_root);
  if (FAILED(hr) || root == nullptr) return failed(FAILED(hr) ? hr : E_UNEXPECTED);
  struct Item {
    UiaPtr<IUIAutomationElement> element;
    int parent;
    int depth;
  };
  std::vector<Item> stack;
  // The container itself (Gesher's window) is not a node: its subtree is.
  std::vector<UiaPtr<IUIAutomationElement>> top;
  g_phase.store("first child");
  hr = Children(walker.get(), cache.get(), root.get(), top);
  if (FAILED(hr)) return failed(hr);
  for (auto it = top.rbegin(); it != top.rend(); ++it) {
    stack.push_back({std::move(*it), -1, 0});
  }
  root.reset();
  unsigned legacy_available = 0, legacy_grouping = 0, legacy_text = 0, legacy_unknown = 0, heading_nodes = 0;
  while (!stack.empty() && static_cast<int>(elements.size()) < max_nodes) {
    g_phase.store("element properties");
    Item item = std::move(stack.back());
    stack.pop_back();
    IUIAutomationElement* e = item.element.get();
    int id = static_cast<int>(elements.size());
    elements.push_back(std::move(item.element));
    BSTR name = nullptr;
    const HRESULT name_status = e->get_CachedName(&name);
    RECT r = {0, 0, 0, 0};
    e->get_CachedBoundingRectangle(&r);
    int type = 0;
    const HRESULT type_status = e->get_CachedControlType(&type);
    uint32_t flags = 0;
    if (CachedBool(e, UIA_IsEnabledPropertyId)) flags |= kEnabled;
    if (CachedBool(e, UIA_IsKeyboardFocusablePropertyId)) flags |= kFocusable;
    if (CachedBool(e, UIA_HasKeyboardFocusPropertyId)) flags |= kFocused;
    if (CachedBool(e, UIA_IsInvokePatternAvailablePropertyId)) flags |= kClickable;
    if (CachedBool(e, UIA_IsTogglePatternAvailablePropertyId)) {
      flags |= kCheckable;
      if (CachedInt(e, UIA_ToggleToggleStatePropertyId, 0) == ToggleState_On) flags |= kChecked;
    }
    bool value = CachedBool(e, UIA_IsValuePatternAvailablePropertyId);
    if (value && !CachedBool(e, UIA_ValueIsReadOnlyPropertyId)) flags |= kEditable;
    if (CachedBool(e, UIA_IsPasswordPropertyId)) flags |= kPassword;
    if (!CachedBool(e, UIA_IsOffscreenPropertyId)) flags |= kVisible;
    if (CachedBool(e, UIA_IsScrollPatternAvailablePropertyId)) flags |= kScrollable;
    // HeadingLevel_None is 80050 (not in mingw-w64's header).
    // Chromium exposed ARIA heading roles before implementing HeadingLevel
    // (older WebView2 runtimes, including 131, have no heading-level value).
    CachedObservation heading_observation, aria_observation;
    int heading_level = CachedInt(e, UIA_HeadingLevelPropertyId, 80050, &heading_observation);
    std::wstring aria_role;
    bool heading = heading_level >= 80051 && heading_level <= 80059;
    if (!heading) {
      // Preserve the existing short circuit: no ARIA query when HeadingLevel
      // already identifies the element as a heading.
      aria_role = CachedString(e, UIA_AriaRolePropertyId, &aria_observation);
      heading = aria_role == L"heading";
    }
    std::wstring native_heading_name;
    // Chromium maps a heading to MSAA grouping, which alone is not evidence
    // of a heading. Only its native provider's actual role/level can add it.
    const bool has_legacy = CachedBool(e, UIA_IsLegacyIAccessiblePatternAvailablePropertyId);
    const int legacy_role = CachedInt(e, UIA_LegacyIAccessibleRolePropertyId, 0);
    legacy_available += has_legacy;
    legacy_grouping += legacy_role == ROLE_SYSTEM_GROUPING;
    legacy_text += legacy_role == 0x29;  // ROLE_SYSTEM_TEXT.
    legacy_unknown += legacy_role == 0;
    // MSAA proxies need not retain the provider's native grouping role. Ask
    // the exact accessible object for heading metadata rather than guessing
    // its semantics from the proxy's control/legacy role or displayed text.
    if (!heading && has_legacy && (type == UIA_PaneControlTypeId || type == UIA_GroupControlTypeId ||
        type == UIA_TextControlTypeId || type == UIA_HeaderControlTypeId)) {
      heading = NativeHeading(e, &native_heading_name);
    }
    heading_nodes += heading;
    if (heading) {
      flags |= kHeading;
    }
    // A missing property and a failing provider currently share the same
    // fallback. Valid control types can also omit heading metadata. Record
    // only bounded scalar receipts; never export page text, names, values,
    // roles or URLs. Provider-route fields are additional cached observations,
    // never inputs to node selection, Android metadata or actions.
    if (diagnostic_count < 64) {
      ++diagnostic_count;
      CachedObservation framework_observation, provider_observation, pid_observation, window_observation;
      std::wstring framework, provider;
      int provider_pid = 0, provider_window = 0;
      if (provider_diagnostics) {
        framework = CachedString(e, UIA_FrameworkIdPropertyId, &framework_observation);
        provider = CachedString(e, UIA_ProviderDescriptionPropertyId, &provider_observation);
        provider_pid = CachedInt(e, UIA_ProcessIdPropertyId, 0, &pid_observation);
        provider_window = CachedInt(e, UIA_NativeWindowHandlePropertyId, 0, &window_observation);
      }
      std::fprintf(stderr,
          "gesher-a11y: cached-property receipt pid=%lu node=%d parent=%d control=%d name-length=%u name-hr=0x%08x control-hr=0x%08x heading-hr=0x%08x heading-vt=%u heading-level=%d aria-hr=0x%08x aria-vt=%u aria-length=%llu is-heading=%d\n",
          GetCurrentProcessId(), id, item.parent, type, name ? SysStringLen(name) : 0,
          static_cast<unsigned>(name_status), static_cast<unsigned>(type_status),
          static_cast<unsigned>(heading_observation.status), static_cast<unsigned>(heading_observation.type),
          heading_level, static_cast<unsigned>(aria_observation.status),
          static_cast<unsigned>(aria_observation.type), static_cast<unsigned long long>(aria_role.size()), heading);
      std::fprintf(stderr,
          "gesher-a11y: provider-route receipt pid=%lu node=%d cached=%d cache-hr=0x%08x chrome=%d android=%d win32=%d msaa=%d proxy=%d server=%d provider-pid=%u provider-hwnd=0x%08x framework-hr=0x%08x framework-vt=%u provider-hr=0x%08x provider-vt=%u pid-hr=0x%08x pid-vt=%u hwnd-hr=0x%08x hwnd-vt=%u\n",
          GetCurrentProcessId(), id, provider_diagnostics, static_cast<unsigned>(provider_cache_status),
          DiagnosticAsciiMatch(framework, L"Chrome"), DiagnosticAsciiMatch(framework, L"Android"),
          DiagnosticAsciiMatch(framework, L"Win32"), DiagnosticAsciiMatch(provider, L"MSAA", true),
          DiagnosticAsciiMatch(provider, L"Proxy", true), DiagnosticAsciiMatch(provider, L"Server", true),
          static_cast<unsigned>(provider_pid), static_cast<unsigned>(provider_window),
          static_cast<unsigned>(framework_observation.status), static_cast<unsigned>(framework_observation.type),
          static_cast<unsigned>(provider_observation.status), static_cast<unsigned>(provider_observation.type),
          static_cast<unsigned>(pid_observation.status), static_cast<unsigned>(pid_observation.type),
          static_cast<unsigned>(window_observation.status), static_cast<unsigned>(window_observation.type));
    }
    if (CachedBool(e, UIA_SelectionItemIsSelectedPropertyId)) flags |= kSelected;
    std::wstring v = value ? CachedString(e, UIA_ValueValuePropertyId) : std::wstring();
    out += std::to_wstring(id) + L"\t" + std::to_wstring(item.parent) + L"\t" +
           std::to_wstring(type) + L"\t" + (native_heading_name.empty() ? Clean(name) : native_heading_name) + L"\t" + v + L"\t" +
           std::to_wstring(r.left) + L" " + std::to_wstring(r.top) + L" " +
           std::to_wstring(r.right) + L" " + std::to_wstring(r.bottom) + L"\t" +
           std::to_wstring(flags) + L"\t" + CachedString(e, UIA_AutomationIdPropertyId) + L"\t" +
           CachedString(e, UIA_HelpTextPropertyId) + L"\n";
    SysFreeString(name);
    if (item.depth >= 64) continue;
    std::vector<UiaPtr<IUIAutomationElement>> kids;
    g_phase.store("element children");
    hr = Children(walker.get(), cache.get(), e, kids);
    if (FAILED(hr)) return failed(hr);
    for (auto it = kids.rbegin(); it != kids.rend(); ++it) {
      stack.push_back({std::move(*it), id, item.depth + 1});
    }
  }
  g_phase.store("idle");
  static unsigned shape_receipts = 0;
  if (shape_receipts++ < 64) std::fprintf(stderr,
      "gesher-a11y: snapshot semantics pid=%lu hwnd=%p nodes=%llu legacy-available=%u legacy-grouping=%u legacy-text=%u legacy-unknown=%u headings=%u\n",
      GetCurrentProcessId(), static_cast<void*>(hwnd), static_cast<unsigned long long>(elements.size()),
      legacy_available, legacy_grouping, legacy_text, legacy_unknown, heading_nodes);
  return snapshot;
}

// action: 1 click (Invoke, else Toggle, else SelectionItem.Select, else the
// legacy default action), 2 focus, 3 set the value, 5 scroll into view.
bool Act(int generation, int id, int action, const std::wstring& text) {
  auto snapshot = g_elements.find(generation);
  if (snapshot == g_elements.end() || !IsWindow(snapshot->second.hwnd) || id < 0 ||
      id >= static_cast<int>(snapshot->second.nodes.size())) return false;
  IUIAutomationElement* e = snapshot->second.nodes[static_cast<size_t>(id)].get();
  switch (action) {
    case 1: {
      IUIAutomationInvokePattern* invoke = nullptr;
      if (SUCCEEDED(e->GetCurrentPatternAs(UIA_InvokePatternId, __uuidof(IUIAutomationInvokePattern),
                                          reinterpret_cast<void**>(&invoke))) && invoke != nullptr) {
        HRESULT hr = invoke->Invoke();
        invoke->Release();
        return SUCCEEDED(hr);
      }
      IUIAutomationTogglePattern* toggle = nullptr;
      if (SUCCEEDED(e->GetCurrentPatternAs(UIA_TogglePatternId, __uuidof(IUIAutomationTogglePattern),
                                          reinterpret_cast<void**>(&toggle))) && toggle != nullptr) {
        HRESULT hr = toggle->Toggle();
        toggle->Release();
        return SUCCEEDED(hr);
      }
      IUIAutomationSelectionItemPattern* select = nullptr;
      if (SUCCEEDED(e->GetCurrentPatternAs(UIA_SelectionItemPatternId,
                                          __uuidof(IUIAutomationSelectionItemPattern),
                                          reinterpret_cast<void**>(&select))) && select != nullptr) {
        HRESULT hr = select->Select();
        select->Release();
        return SUCCEEDED(hr);
      }
      IUIAutomationLegacyIAccessiblePattern* legacy = nullptr;
      if (SUCCEEDED(e->GetCurrentPatternAs(UIA_LegacyIAccessiblePatternId,
                                          __uuidof(IUIAutomationLegacyIAccessiblePattern),
                                          reinterpret_cast<void**>(&legacy))) && legacy != nullptr) {
        HRESULT hr = legacy->DoDefaultAction();
        legacy->Release();
        return SUCCEEDED(hr);
      }
      return false;
    }
    case 2:
      return SUCCEEDED(e->SetFocus());
    case 3: {
      IUIAutomationValuePattern* value = nullptr;
      if (FAILED(e->GetCurrentPatternAs(UIA_ValuePatternId, __uuidof(IUIAutomationValuePattern),
                                       reinterpret_cast<void**>(&value))) || value == nullptr) {
        return false;
      }
      BSTR b = SysAllocStringLen(text.data(), static_cast<UINT>(text.size()));
      HRESULT hr = value->SetValue(b);
      SysFreeString(b);
      value->Release();
      return SUCCEEDED(hr);
    }
    case 5: {
      IUIAutomationScrollItemPattern* scroll = nullptr;
      if (FAILED(e->GetCurrentPatternAs(UIA_ScrollItemPatternId, __uuidof(IUIAutomationScrollItemPattern),
                                       reinterpret_cast<void**>(&scroll))) || scroll == nullptr) {
        return false;
      }
      HRESULT hr = scroll->ScrollIntoView();
      scroll->Release();
      return SUCCEEDED(hr);
    }
    default:
      return false;
  }
}

// --- JNI ------------------------------------------------------------------------

std::wstring Str(JNIEnv* env, jstring s) {
  if (s == nullptr) return std::wstring();
  jsize n = env->GetStringLength(s);
  std::wstring out(static_cast<size_t>(n), L'\0');
  if (n > 0) env->GetStringRegion(s, 0, n, reinterpret_cast<jchar*>(&out[0]));
  return out;
}

jstring UiaClient_nativeSnapshot(JNIEnv* env, jclass, jlong hwnd, jint max_nodes, jint timeout_ms) {
  struct Result {
    std::unique_ptr<PendingSnapshot> pending;
    std::wstring text;
  };
  auto result = std::make_shared<Result>();
  HWND h = reinterpret_cast<HWND>(static_cast<intptr_t>(hwnd));
  if (!RunOnUiaThread([h, max_nodes, result] { result->pending = Snapshot(h, max_nodes); },
                      static_cast<DWORD>(timeout_ms),
                      [result] {
                        // This callback and timeout cancellation are serialized.
                        // Only complete, received trees may retire action targets.
                        // A successful empty tree has a generation line; failures
                        // have no text and become a null Java snapshot.
                        if (result->pending == nullptr) return;
                        int generation = ++g_generation;
                        result->text = L"gen\t" + std::to_wstring(generation) + L"\n" +
                                       result->pending->text;
                        g_elements.emplace(generation, std::move(result->pending->elements));
                      },
                      [h, result] {
                        result->pending.reset();
                        ReleaseElements(h);
                      },
                      /*skip_abandoned=*/true)) {
    std::fprintf(stderr, "gesher-a11y: UIA snapshot of %p timed out at %s\n",
                 static_cast<void*>(h), g_phase.load());
    return nullptr;
  }
  if (result->text.empty()) return nullptr;
  return env->NewString(reinterpret_cast<const jchar*>(result->text.data()),
                        static_cast<jsize>(result->text.size()));
}

jboolean UiaClient_nativeAct(JNIEnv* env, jclass, jint generation, jint id, jint action,
                             jstring text) {
  auto ok = std::make_shared<bool>(false);
  std::wstring t = Str(env, text);
  if (!RunOnUiaThread([=] { *ok = Act(generation, id, action, t); }, 3000)) return JNI_FALSE;
  return *ok ? JNI_TRUE : JNI_FALSE;
}

// The client area's origin on the screen: x << 32 | y (unsigned 32 bits each).
jlong UiaClient_nativeClientOrigin(JNIEnv*, jclass, jlong hwnd) {
  POINT p = {0, 0};
  ClientToScreen(reinterpret_cast<HWND>(static_cast<intptr_t>(hwnd)), &p);
  return (static_cast<jlong>(static_cast<uint32_t>(p.x)) << 32) | static_cast<uint32_t>(p.y);
}

const JNINativeMethod kMethods[] = {
    {"nativeClientOrigin", "(J)J", NATIVEHELPER_SYSV_JNI_ENTRY(UiaClient_nativeClientOrigin)},
    {"nativeSnapshot", "(JII)Ljava/lang/String;", NATIVEHELPER_SYSV_JNI_ENTRY(UiaClient_nativeSnapshot)},
    {"nativeAct", "(IIILjava/lang/String;)Z", NATIVEHELPER_SYSV_JNI_ENTRY(UiaClient_nativeAct)},
};

}  // namespace

jint RegisterUiaClientNatives(JNIEnv* env) {
  jclass c = env->FindClass("com/gesher/app/accessibility/UiaClient");
  if (c == nullptr) return JNI_ERR;
  jint r = env->RegisterNatives(c, kMethods, sizeof(kMethods) / sizeof(kMethods[0]));
  env->DeleteLocalRef(c);
  return r == JNI_OK ? JNI_OK : JNI_ERR;
}
