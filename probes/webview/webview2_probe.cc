// Gesher: the WebView2 probe (docs/webview.md): compat/webview's host without
// Java. A top-level window (red) with a WebView2 in a child window at
// (0, 100, 400x300):
//   1. the loader and the installed runtime's version;
//   2. HTML (green) through NavigateToString whose script calls the bridge
//      host object (gesherBridge.call) synchronously; ExecuteScript reads the
//      result and the title back;
//   3. CapturePreview (PNG, decoded with WIC) is green; PrintWindow with
//      PW_RENDERFULLCONTENT shows the green WebView at its bounds over the
//      red window (reported; DirectComposition content may not be captured);
//   4. a request to https://gesher-file.example/ answered by the listener
//      (WebResourceRequested with a deferral): a blue page;
//   5. CORS for a page of https://gesher-file.example that fetches another
//      origin (issue #784): as INFO, (a) the Listener answering the other
//      origin through WebResourceRequested, with or without CORS headers,
//      preflight OPTIONS included, and (b) a real server
//      (https://example.com) that does not allow the file origin; then (c)
//      WebSettings.setAllowUniversalAccessFromFileURLs's mechanism
//      (FileOriginCors: DevTools Fetch answering the file origin's preflights
//      and adding CORS headers to its cross-origin responses), checked, with
//      another origin's page left as it was. The checks that need the network
//      count only when https://example.com is reachable.
//
//   webview2_probe.exe [user-data-dir]
// Exit code 0 when 1, 2, 3 (preview), 4 and 5 (c) pass; 2 when no runtime is
// installed.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wincodec.h>

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include "webview_host.h"

using gesher::webview::Host;
using gesher::webview::HostOptions;

namespace {

std::mutex g_mutex;
std::vector<std::wstring> g_log;
std::atomic<int> g_finished{0};
std::wstring g_script_result;
std::atomic<bool> g_script_done{false};
std::atomic<int64_t> g_script_id{-1};    // the callback id of the last script result
std::atomic<int64_t> g_script_want{-1};  // the one RunScript waits for
std::atomic<int64_t> g_next_script{100};
std::vector<uint8_t> g_png;
std::atomic<bool> g_png_done{false};
std::atomic<bool> g_ready{false};
std::atomic<bool> g_failed{false};
std::atomic<int> g_bridge_calls{0};
Host* g_host = nullptr;

void Log(const std::wstring& s) {
  std::lock_guard<std::mutex> lock(g_mutex);
  wprintf(L"probe: %ls\n", s.c_str());
  fflush(stdout);
}

// Step 5 (issue #784): a second origin the Listener answers, and what reached
// the Listener (WebResourceRequested) and DevTools Fetch.
constexpr wchar_t kCorsOrigin[] = L"https://gesher-cors.example";
constexpr wchar_t kRealOrigin[] = L"https://example.com";
std::mutex g_seen_mutex;
std::wstring g_cors_seen;   // "METHOD /path origin=...; " per request
std::wstring g_fetch_seen;  // "METHOD stage=request|response(status); " per pause
constexpr int64_t kFetchCallbacks = 2000;  // CallDevTools ids of step 5
// The production Fetch.enable (kFetchCallbacks): 0 pending, 1 done, -1 refused.
std::atomic<int> g_fetch_enabled{0};

void Seen(std::wstring* where, const std::wstring& s) {
  std::lock_guard<std::mutex> lock(g_seen_mutex);
  *where += s + L"; ";
}

std::wstring TakeSeen(std::wstring* where) {
  std::lock_guard<std::mutex> lock(g_seen_mutex);
  std::wstring out;
  out.swap(*where);
  return out;
}

// A header's value from "Name: value\r\n..." (name case-insensitive), or "-".
std::wstring HeaderValue(const std::wstring& headers, const std::wstring& name) {
  size_t start = 0;
  while (start < headers.size()) {
    size_t end = headers.find(L"\r\n", start);
    if (end == std::wstring::npos) end = headers.size();
    std::wstring line = headers.substr(start, end - start);
    size_t colon = line.find(L':');
    if (colon == name.size() && _wcsnicmp(line.c_str(), name.c_str(), name.size()) == 0) {
      size_t v = colon + 1;
      while (v < line.size() && line[v] == L' ') ++v;
      return line.substr(v);
    }
    start = end + 2;
  }
  return L"-";
}

// The string value of the first "key":"..." in a JSON text (no escapes), or "".
std::wstring JsonString(const std::wstring& json, const std::wstring& key) {
  std::wstring needle = L"\"" + key + L"\":\"";
  size_t at = json.find(needle);
  if (at == std::wstring::npos) return L"";
  at += needle.size();
  size_t end = json.find(L'"', at);
  return end == std::wstring::npos ? L"" : json.substr(at, end - at);
}

// The integer value of the first "key":N in a JSON text, or -1.
long JsonInt(const std::wstring& json, const std::wstring& key) {
  std::wstring needle = L"\"" + key + L"\":";
  size_t at = json.find(needle);
  if (at == std::wstring::npos) return -1;
  return wcstol(json.c_str() + at + needle.size(), nullptr, 10);
}

// The page of step 5: fetch(name, url, init) resolves to "name=okSTATUS" or
// "name=blocked:ERROR" (CORS failures are a TypeError with no detail).
constexpr char kCorsPage[] =
    "<!doctype html><html><head><title>cors</title></head>"
    "<body style='margin:0;background:#ffff00'><script>"
    "window.probeFetch = async function (name, url, init) {"
    "  try { const r = await fetch(url, init); await r.text(); return name + '=ok' + r.status; }"
    "  catch (e) { return name + '=blocked:' + e.name; }"
    "};"
    "window.probeRun = function (out, list) {"
    "  (async () => { const r = [];"
    "    for (const [name, url, init] of list) r.push(await window.probeFetch(name, url, init));"
    "    window[out] = r.join(' '); })();"
    "  return 'started';"
    "};"
    "document.title = 'cors ' + location.origin;"
    "</script></body></html>";

// Answers a request to kCorsOrigin. /none: no CORS headers; /acao: the file
// origin allowed; /cred: and credentials; /put: a preflight allowing PUT with
// X-Probe; /putdeny: a preflight with no CORS headers, then a PUT with them.
void AnswerCors(int64_t id, const std::wstring& url, const std::wstring& method,
                const std::wstring& headers) {
  std::wstring path = url.substr(wcslen(kCorsOrigin));
  Seen(&g_cors_seen, method + L" " + path + L" origin=" + HeaderValue(headers, L"Origin"));
  std::wstring allow = std::wstring(L"Access-Control-Allow-Origin: ") +
                       gesher::webview::kFileOrigin + L"\r\n";
  std::wstring out = L"Content-Type: text/plain\r\n";
  int status = 200;
  if (method == L"OPTIONS") {
    status = 204;
    if (path == L"/put") {
      out += allow + L"Access-Control-Allow-Methods: PUT\r\n"
                     L"Access-Control-Allow-Headers: x-probe, content-type\r\n";
    }
  } else if (path == L"/acao" || path == L"/put" || path == L"/putdeny") {
    out += allow;
  } else if (path == L"/cred") {
    out += allow + L"Access-Control-Allow-Credentials: true\r\n";
  }
  std::string body = status == 204 ? "" : "x";
  g_host->RespondToRequest(id, status, status == 204 ? L"No Content" : L"OK", out,
                           std::vector<uint8_t>(body.begin(), body.end()));
}

// FileOriginCors.ENABLE_PARAMS (app/java/com/gesher/app/webview): the pauses
// WebSettings.setAllowUniversalAccessFromFileURLs(true) asks for.
constexpr wchar_t kFileOriginCorsPatterns[] =
    L"{\"patterns\":["
    L"{\"urlPattern\":\"*\",\"resourceType\":\"XHR\",\"requestStage\":\"Request\"},"
    L"{\"urlPattern\":\"*\",\"resourceType\":\"Fetch\",\"requestStage\":\"Request\"},"
    L"{\"urlPattern\":\"*\",\"resourceType\":\"XHR\",\"requestStage\":\"Response\"},"
    L"{\"urlPattern\":\"*\",\"resourceType\":\"Fetch\",\"requestStage\":\"Response\"}]}";

// Fetch.requestPaused, answered as GesherWebViewProvider.fileOriginPaused does:
// the file origin's cross-origin preflight is allowed as asked, its
// cross-origin responses get CORS headers allowing it, and every other pause
// continues unchanged. (The probe replaces the response's headers with
// Content-Type and the CORS pair; FileOriginCors keeps them.)
void OnFetchPaused(const std::wstring& params) {
  std::wstring request_id = JsonString(params, L"requestId");
  std::wstring method = JsonString(params, L"method");
  std::wstring url = JsonString(params, L"url");
  std::wstring origin = JsonString(params, L"Origin");
  long status = JsonInt(params, L"responseStatusCode");
  std::wstring file = gesher::webview::kFileOrigin;
  bool applies = origin == file && url != file && url.rfind(file + L"/", 0) != 0 &&
                 params.find(L"\"responseErrorReason\"") == std::wstring::npos;
  Seen(&g_fetch_seen, method + L" " + JsonString(params, L"resourceType") +
                          (status < 0 ? std::wstring(L" request")
                                      : L" response(" + std::to_wstring(status) + L")") +
                          (applies ? L" file-origin" : L" other"));
  std::wstring id = L"\"requestId\":\"" + request_id + L"\"";
  std::wstring cors = L"{\"name\":\"Access-Control-Allow-Origin\",\"value\":\"" + file +
                      L"\"},{\"name\":\"Access-Control-Allow-Credentials\",\"value\":\"true\"}";
  // FileOriginCors.isPreflight: OPTIONS with Access-Control-Request-Method.
  std::wstring asked_method = JsonString(params, L"Access-Control-Request-Method");
  if (applies && status < 0 && method == L"OPTIONS" && !asked_method.empty()) {
    std::wstring asked_headers = JsonString(params, L"Access-Control-Request-Headers");
    std::wstring headers = cors + L",{\"name\":\"Access-Control-Allow-Methods\",\"value\":\"" +
                           (asked_method.empty() ? L"GET, HEAD, POST, PUT, DELETE, PATCH, OPTIONS"
                                                 : asked_method) +
                           L"\"}";
    if (!asked_headers.empty()) {
      headers += L",{\"name\":\"Access-Control-Allow-Headers\",\"value\":\"" + asked_headers +
                 L"\"}";
    }
    g_host->CallDevTools(L"Fetch.fulfillRequest",
                         L"{" + id + L",\"responseCode\":204,\"responseHeaders\":[" + headers +
                             L"]}",
                         kFetchCallbacks + 1);
  } else if (applies && status >= 0) {
    g_host->CallDevTools(L"Fetch.continueResponse",
                         L"{" + id + L",\"responseCode\":" + std::to_wstring(status) +
                             L",\"responseHeaders\":[{\"name\":\"Content-Type\",\"value\":"
                             L"\"text/plain\"}," + cors + L"]}",
                         kFetchCallbacks + 3);
  } else {
    // Unchanged, at either stage (as fileOriginPaused does).
    g_host->CallDevTools(L"Fetch.continueRequest", L"{" + id + L"}", kFetchCallbacks + 2);
  }
}

class ProbeListener final : public gesher::webview::Listener {
 public:
  void OnEvent(int32_t type, int64_t id, int32_t arg, const std::wstring& a, const std::wstring& b,
               const std::wstring&, const std::vector<uint8_t>* bytes) override {
    switch (type) {
      case gesher::webview::kReady:
        Log(L"ready, runtime " + a);
        g_ready = true;
        break;
      case gesher::webview::kFailed:
        Log(L"failed: " + a);
        g_failed = true;
        break;
      case gesher::webview::kPageStarted:
        Log(L"page started: " + a);
        break;
      case gesher::webview::kPageFinished:
        Log(L"page finished: " + a + L" (status " + std::to_wstring(arg) + L", http " +
            std::to_wstring(id) + L")");
        ++g_finished;
        break;
      case gesher::webview::kTitle:
        Log(L"title: " + a);
        break;
      case gesher::webview::kConsole:
        Log(L"console " + a + L": " + b.substr(0, 200));
        break;
      case gesher::webview::kScriptResult:
        g_script_result = a;
        g_script_id = id;
        g_script_done = true;
        break;
      case gesher::webview::kCapture:
        if (bytes != nullptr) g_png = *bytes;
        Log(L"capture: " + std::to_wstring(g_png.size()) + L" bytes, hr " + std::to_wstring(arg));
        g_png_done = true;
        break;
      case gesher::webview::kDevToolsEvent:
        if (a == L"Fetch.requestPaused") OnFetchPaused(b);
        break;
      case gesher::webview::kDevToolsResult:
        if (id == kFetchCallbacks) {
          g_fetch_enabled = FAILED(arg) || a.find(L"\"error\"") != std::wstring::npos ? -1 : 1;
        }
        if (id >= kFetchCallbacks && (FAILED(arg) || a.find(L"error") != std::wstring::npos)) {
          Log(L"devtools " + std::to_wstring(id) + L" hr " + std::to_wstring(arg) + L": " +
              a.substr(0, 300));
        }
        break;
      default:
        break;
    }
  }
  bool OnNavigationStarting(const std::wstring& url, bool, bool, int64_t) override {
    Log(L"navigation starting (page): " + url);
    return false;
  }
  void OnResourceRequest(int64_t id, const std::wstring& url, const std::wstring& method,
                         const std::wstring& headers, int32_t context, bool main_frame) override {
    Log(L"request " + method + L" " + url + L" context " + std::to_wstring(context) +
        (main_frame ? L" (main frame)" : L""));
    if (url.rfind(std::wstring(kCorsOrigin) + L"/", 0) == 0) {
      AnswerCors(id, url, method, headers);
    } else if (url.rfind(std::wstring(gesher::webview::kFileOrigin) + L"/cors/", 0) == 0) {
      std::string html = kCorsPage;
      g_host->RespondToRequest(id, 200, L"OK", L"Content-Type: text/html\r\n",
                               std::vector<uint8_t>(html.begin(), html.end()));
    } else if (url.rfind(gesher::webview::kFileOrigin, 0) == 0) {
      std::string html =
          "<!doctype html><html><body style='margin:0;background:#0000ff'>"
          "<script>document.title='served'</script></body></html>";
      g_host->RespondToRequest(id, 200, L"OK", L"Content-Type: text/html\r\n",
                               std::vector<uint8_t>(html.begin(), html.end()));
    } else {
      g_host->RespondToRequest(id, 0, L"", L"", {});
    }
  }
  std::wstring OnBridgeCall(const std::wstring& object, const std::wstring& method,
                            const std::wstring& args) override {
    ++g_bridge_calls;
    Log(L"bridge call " + object + L"." + method + L"(" + args + L")");
    if (method == L"add") return L"{\"v\":5}";
    return L"{\"e\":\"no such method\"}";
  }
  void OnDestroyed() override {}
};

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  if (msg == WM_PAINT) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(hwnd, &ps);
    HBRUSH red = CreateSolidBrush(RGB(255, 0, 0));
    FillRect(dc, &ps.rcPaint, red);
    DeleteObject(red);
    EndPaint(hwnd, &ps);
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

// Pumps this thread's messages until done() or the timeout.
bool Wait(int ms, bool (*done)()) {
  DWORD end = GetTickCount() + ms;
  while (!done()) {
    if (static_cast<int>(end - GetTickCount()) <= 0) return false;
    MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }
  return true;
}

void Pump(int ms) {
  Wait(ms, [] { return false; });
}

// The PNG's pixel at (x, y) as 0xRRGGBB, or -1.
long PngPixel(const std::vector<uint8_t>& png, int fx, int fy, int* width, int* height) {
  IWICImagingFactory* factory = nullptr;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                              IID_IWICImagingFactory, reinterpret_cast<void**>(&factory)))) {
    return -1;
  }
  long out = -1;
  IStream* stream = SHCreateMemStream(png.data(), static_cast<UINT>(png.size()));
  IWICBitmapDecoder* decoder = nullptr;
  IWICBitmapFrameDecode* frame = nullptr;
  IWICFormatConverter* converter = nullptr;
  if (stream != nullptr &&
      SUCCEEDED(factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnLoad,
                                                 &decoder)) &&
      SUCCEEDED(decoder->GetFrame(0, &frame)) &&
      SUCCEEDED(factory->CreateFormatConverter(&converter)) &&
      SUCCEEDED(converter->Initialize(frame, GUID_WICPixelFormat32bppBGRA,
                                      WICBitmapDitherTypeNone, nullptr, 0,
                                      WICBitmapPaletteTypeCustom))) {
    UINT w = 0, h = 0;
    converter->GetSize(&w, &h);
    *width = static_cast<int>(w);
    *height = static_cast<int>(h);
    int x = fx < 0 ? static_cast<int>(w) / 2 : fx, y = fy < 0 ? static_cast<int>(h) / 2 : fy;
    uint32_t px = 0;
    WICRect r = {x, y, 1, 1};
    if (x < static_cast<int>(w) && y < static_cast<int>(h) &&
        SUCCEEDED(converter->CopyPixels(&r, 4, 4, reinterpret_cast<BYTE*>(&px)))) {
      out = static_cast<long>(px & 0xffffff);
    }
  }
  if (converter) converter->Release();
  if (frame) frame->Release();
  if (decoder) decoder->Release();
  if (stream) stream->Release();
  factory->Release();
  return out;
}

// PrintWindow(PW_RENDERFULLCONTENT) of the window's client area at (x, y).
long PrintPixel(HWND hwnd, int x, int y) {
  RECT rc;
  GetClientRect(hwnd, &rc);
  RECT wr;
  GetWindowRect(hwnd, &wr);
  int w = wr.right - wr.left, h = wr.bottom - wr.top;
  HDC screen = GetDC(nullptr);
  HDC dc = CreateCompatibleDC(screen);
  BITMAPINFO bi = {};
  bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
  bi.bmiHeader.biWidth = w;
  bi.bmiHeader.biHeight = -h;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  void* bits = nullptr;
  HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  HGDIOBJ old = SelectObject(dc, bmp);
  long out = -1;
  if (PrintWindow(hwnd, dc, 2 /* PW_RENDERFULLCONTENT */)) {
    POINT origin = {0, 0};
    ClientToScreen(hwnd, &origin);
    int cx = origin.x - wr.left + x, cy = origin.y - wr.top + y;
    if (cx >= 0 && cy >= 0 && cx < w && cy < h) {
      out = static_cast<long>(static_cast<uint32_t*>(bits)[cy * w + cx] & 0xffffff);
    }
  }
  SelectObject(dc, old);
  DeleteObject(bmp);
  DeleteDC(dc);
  ReleaseDC(nullptr, screen);
  return out;
}

bool IsColor(long px, long want) {
  if (px < 0) return false;
  for (int shift = 0; shift < 24; shift += 8) {
    int a = (px >> shift) & 0xff, b = (want >> shift) & 0xff;
    if (a - b > 24 || b - a > 24) return false;
  }
  return true;
}

std::atomic<int> g_finished_target{0};

// Starts window.probeRun(out, list) in the page and waits for window[out]:
// the results as a JSON string, or "" when they do not come in time.
// Runs a script and waits (at most ms) for its own result, not a late one of
// an earlier script: true when it came (g_script_result).
bool RunScript(const std::wstring& script, int ms) {
  g_script_want = g_next_script++;
  g_script_done = false;
  g_host->ExecuteScript(script, g_script_want.load());
  return Wait(ms, [] { return g_script_done.load() && g_script_id.load() == g_script_want.load(); });
}

// Starts window.probeRun(out, list) in the page and waits (about ms in all)
// for window[out]: the results as a JSON string, or "" when they do not come.
std::wstring RunCorsPhase(const std::wstring& out, const std::wstring& list, int ms) {
  DWORD end = GetTickCount() + ms;
  RunScript(L"window.probeRun('" + out + L"', " + list + L")", 5000);
  while (static_cast<int>(end - GetTickCount()) > 0) {
    Pump(250);
    if (!RunScript(L"typeof window." + out + L" === 'string' ? window." + out + L" : ''", 3000)) {
      continue;
    }
    if (g_script_result.size() > 2) return g_script_result;  // not ""
  }
  return L"";
}

// Step 5 (issue #784). A page at the file origin fetches another origin:
// "=ok<status>" passed CORS, "=blocked:TypeError" did not. (a) and (b) are
// reported as INFO; (c), WebSettings.setAllowUniversalAccessFromFileURLs's
// mechanism, returns its failures (the network's checks count only when the
// network is reachable).
int CorsExperiment() {
  const std::wstring put =
      L"{method:'PUT',headers:{'X-Probe':'1','Content-Type':'application/json'},body:'{}'";
  Host::Settings settings;
  settings.javascript = true;
  settings.intercept_all = true;  // kCorsOrigin's requests reach the Listener
  g_host->SetSettings(settings);
  g_finished_target = g_finished.load() + 1;
  g_host->Navigate(std::wstring(gesher::webview::kFileOrigin) + L"/cors/index.html", L"");
  if (!Wait(30000, [] { return g_finished.load() >= g_finished_target.load(); })) {
    wprintf(L"FAIL  webview2: the CORS page did not load\n");
    return 1;
  }
  Pump(500);

  // (a) The other origin answered by the Listener (WebResourceRequested).
  std::wstring h = kCorsOrigin;
  std::wstring a = RunCorsPhase(
      L"corsListener",
      L"[['none','" + h + L"/none'],['acao','" + h + L"/acao'],"
      L"['cred','" + h + L"/cred',{credentials:'include'}],"
      L"['credNoAcac','" + h + L"/acao',{credentials:'include'}],"
      L"['put','" + h + L"/put'," + put + L"}],['putdeny','" + h + L"/putdeny'," + put + L"}]]",
      20000);
  wprintf(L"INFO  cors (#784) listener: %ls\n", a.empty() ? L"(no result)" : a.c_str());
  wprintf(L"INFO  cors (#784) listener saw: %ls\n", TakeSeen(&g_cors_seen).c_str());

  // (b) A real server without CORS headers for this origin, first as is...
  settings.intercept_all = false;
  g_host->SetSettings(settings);
  std::wstring r = kRealOrigin;
  std::wstring fresh = L"cache:'no-store'";
  std::wstring list = L"[['real','" + r + L"/',{" + fresh + L"}],"
                      L"['realCred','" + r + L"/',{credentials:'include'," + fresh + L"}],"
                      L"['realPut','" + r + L"/'," + put + L"," + fresh + L"}]]";
  std::wstring plain = RunCorsPhase(L"corsReal", list, 20000);
  wprintf(L"INFO  cors (#784) network, no interception: %ls\n",
          plain.empty() ? L"(no result)" : plain.c_str());

  // ...then as WebSettings.setAllowUniversalAccessFromFileURLs(true) has it
  // (FileOriginCors): DevTools Fetch with its patterns, answered as
  // fileOriginPaused does. The Listener sees every request again, as with an
  // app's shouldInterceptRequest, and lets the real ones go to the network.
  int failures = 0;
  settings.intercept_all = true;
  g_host->SetSettings(settings);
  g_host->ListenDevTools(L"Fetch.requestPaused");
  // First, every resource type at the request stage: the resource type a
  // preflight has in Fetch (INFO).
  g_host->CallDevTools(L"Fetch.enable",
                       L"{\"patterns\":[{\"urlPattern\":\"" + r +
                           L"/*\",\"requestStage\":\"Request\"}]}",
                       kFetchCallbacks + 5);
  Pump(1000);
  std::wstring typed = RunCorsPhase(L"corsTyped", L"[['typedPut','" + r + L"/'," + put + L"," +
                                                      fresh + L"}]]",
                                    15000);
  wprintf(L"INFO  cors (#784) resource types, untyped request-stage pauses: %ls | %ls\n",
          TakeSeen(&g_fetch_seen).c_str(), typed.empty() ? L"(no result)" : typed.c_str());
  g_host->CallDevTools(L"Fetch.enable", kFileOriginCorsPatterns, kFetchCallbacks);
  Wait(10000, [] { return g_fetch_enabled.load() != 0; });
  if (g_fetch_enabled.load() != 1) {
    ++failures;
    wprintf(L"FAIL  webview2: universal access from file URLs: Fetch.enable with FileOriginCors's "
            L"patterns (%ls)\n", g_fetch_enabled.load() < 0 ? L"refused" : L"no answer");
  } else {
    wprintf(L"PASS  webview2: universal access from file URLs: Fetch.enable with "
            L"FileOriginCors's patterns\n");
  }
  std::wstring f = gesher::webview::kFileOrigin;
  std::wstring fixed = RunCorsPhase(
      L"corsFixed",
      L"[['net','" + r + L"/',{mode:'no-cors'," + fresh + L"}]," + list.substr(1, list.size() - 2) +
          L",['asset','" + f + L"/probe/asset.txt',{" + fresh + L"}],"
          L"['xhrListener','" + h + L"/none',{" + fresh + L"}]]",
      20000);
  wprintf(L"INFO  cors (#784) universal access: %ls\n",
          fixed.empty() ? L"(no result)" : fixed.c_str());
  wprintf(L"INFO  cors (#784) universal access, Fetch paused: %ls\n",
          TakeSeen(&g_fetch_seen).c_str());
  TakeSeen(&g_cors_seen);
  bool network = fixed.find(L"net=ok") != std::wstring::npos;
  auto expect = [&](const wchar_t* what, const wchar_t* token, bool needs_network) {
    bool ok = fixed.find(token) != std::wstring::npos;
    const wchar_t* verdict = ok ? L"PASS" : (needs_network && !network ? L"INFO" : L"FAIL");
    if (!ok && (!needs_network || network)) ++failures;
    wprintf(L"%ls  webview2: universal access from file URLs: %ls%ls\n", verdict, what,
            ok || !needs_network || network ? L"" : L" (no network)");
  };
  expect(L"a cross-origin GET from the file origin passes CORS", L"real=ok200", true);
  expect(L"with credentials", L"realCred=ok200", true);
  expect(L"a preflighted PUT reaches the server", L"realPut=ok", true);
  expect(L"the file origin's own resources still load", L"asset=ok200", false);
  wprintf(L"INFO  cors (#784) a cross-origin response the Listener supplies: %ls\n",
          fixed.find(L"xhrListener=ok") != std::wstring::npos ? L"passes" : L"blocked");

  // A page of another origin (NavigateToString: an opaque origin) is untouched:
  // still blocked, and its pauses continue (a no-cors request completes).
  g_finished_target = g_finished.load() + 1;
  std::string html = kCorsPage;
  g_host->NavigateToString(std::wstring(html.begin(), html.end()));
  if (Wait(30000, [] { return g_finished.load() >= g_finished_target.load(); })) {
    Pump(500);
    std::wstring other = RunCorsPhase(
        L"corsOther",
        L"[['opaque','" + r + L"/',{" + fresh + L"}],"
        L"['opaqueNet','" + r + L"/',{mode:'no-cors'," + fresh + L"}]]",
        20000);
    wprintf(L"INFO  cors (#784) another origin, universal access on: %ls\n",
            other.empty() ? L"(no result)" : other.c_str());
    std::wstring other_seen = TakeSeen(&g_fetch_seen);
    wprintf(L"INFO  cors (#784) another origin, Fetch paused: %ls\n", other_seen.c_str());
    // Only meaningful if its requests were paused and judged "other".
    bool blocked = other.find(L"opaque=blocked") != std::wstring::npos &&
                   other_seen.find(L" other") != std::wstring::npos &&
                   other_seen.find(L"file-origin") == std::wstring::npos;
    bool continued = other.find(L"opaqueNet=ok") != std::wstring::npos;
    // No result at all without the network is not a finding.
    bool counted = !other.empty() || network;
    if (!blocked && counted) ++failures;
    wprintf(L"%ls  webview2: universal access from file URLs: another origin's request is "
            L"paused, left alone and still blocked%ls\n",
            blocked ? L"PASS" : (counted ? L"FAIL" : L"INFO"),
            blocked || counted ? L"" : L" (no network)");
    if (!continued && network) ++failures;
    wprintf(L"%ls  webview2: universal access from file URLs: another origin's request "
            L"continues unchanged%ls\n",
            continued ? L"PASS" : (network ? L"FAIL" : L"INFO"),
            continued || network ? L"" : L" (no network)");
  } else {
    ++failures;
    wprintf(L"FAIL  webview2: universal access from file URLs: the other page did not load\n");
  }
  g_host->CallDevTools(L"Fetch.disable", L"{}", kFetchCallbacks + 4);
  Pump(500);
  return failures;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  _putenv("GESHER_WEBVIEW_DEBUG=1");  // the bridge reports how it is called
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  int failures = 0;
  Log(std::wstring(L"loader: ") + std::wstring(gesher::webview::LoaderKind(),
                                              gesher::webview::LoaderKind() +
                                                  strlen(gesher::webview::LoaderKind())));
  HRESULT hr = S_OK;
  std::wstring version = Host::RuntimeVersion(&hr);
  if (version.empty()) {
    wprintf(L"FAIL  no WebView2 Runtime (hr 0x%08lx)\n", static_cast<unsigned long>(hr));
    return 2;
  }
  wprintf(L"PASS  webview2: the loader finds the WebView2 Runtime %ls\n", version.c_str());

  wchar_t temp[MAX_PATH];
  GetTempPathW(MAX_PATH, temp);
  std::wstring user_data = argc > 1 ? argv[1] : std::wstring(temp) + L"gesher-webview2-probe";
  Host::Configure(user_data, L"");

  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = WndProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"GesherWebViewProbe";
  RegisterClassExW(&wc);
  RECT r = {0, 0, 400, 500};
  AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
  HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"Gesher WebView2 probe",
                              WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, 50, 50, r.right - r.left,
                              r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
  ShowWindow(hwnd, SW_SHOWNOACTIVATE);
  UpdateWindow(hwnd);

  ProbeListener listener;
  HostOptions options;
  options.parent = hwnd;
  g_host = Host::Create(&listener, options);
  Host::Settings settings;
  settings.javascript = true;
  g_host->SetSettings(settings);
  g_host->SetBounds(hwnd, 0, 100, 400, 300, 0, 100, 400, 300, true);
  g_host->SetDocumentScript(
      L"window.bridgeResult = (function(){ try {"
      L" return chrome.webview.hostObjects.sync.gesherBridge.callJava('probe','add','[2,3]');"
      L" } catch (e) { return 'error: ' + e; } })();");
  g_host->NavigateToString(
      L"<!doctype html><html><head><title>probe</title></head>"
      L"<body style='margin:0;background:#00ff00'>"
      L"<script>console.log('bridge said ' + window.bridgeResult)</script></body></html>");

  if (!Wait(60000, [] { return g_finished.load() >= 1 || g_failed.load(); }) || g_failed) {
    wprintf(L"FAIL  webview2: the page did not load\n");
    return 1;
  }
  Pump(1000);
  g_host->ExecuteScript(L"document.title + '|' + window.bridgeResult", 1);
  Wait(20000, [] { return g_script_done.load(); });
  std::wstring want = L"\"probe|{\\\"v\\\":5}\"";
  if (g_script_result == want && g_bridge_calls > 0) {
    wprintf(L"PASS  webview2: HTML with a script calling the bridge host object synchronously, "
            L"ExecuteScript returns %ls\n", g_script_result.c_str());
  } else {
    wprintf(L"FAIL  webview2: ExecuteScript returned %ls (wanted %ls), %d bridge calls\n",
            g_script_result.c_str(), want.c_str(), g_bridge_calls.load());
    ++failures;
  }

  g_host->CapturePreview(2);
  Wait(20000, [] { return g_png_done.load(); });
  int pw = 0, ph = 0;
  long center = g_png.empty() ? -1 : PngPixel(g_png, -1, -1, &pw, &ph);
  if (IsColor(center, 0x00ff00)) {
    wprintf(L"PASS  webview2: CapturePreview %dx%d, green (0x%06lx)\n", pw, ph, center);
  } else {
    wprintf(L"FAIL  webview2: CapturePreview %dx%d center 0x%06lx\n", pw, ph, center);
    ++failures;
  }
  long in_view = PrintPixel(hwnd, 200, 250), above = PrintPixel(hwnd, 200, 50);
  wprintf(L"%ls  webview2: PrintWindow(PW_RENDERFULLCONTENT): 0x%06lx in the WebView's bounds, "
          L"0x%06lx above them\n",
          IsColor(in_view, 0x00ff00) && IsColor(above, 0xff0000) ? L"PASS" : L"INFO", in_view,
          above);

  g_host->Navigate(std::wstring(gesher::webview::kFileOrigin) + L"/probe/index.html", L"");
  if (!Wait(30000, [] { return g_finished.load() >= 2; })) {
    wprintf(L"FAIL  webview2: the served page did not load\n");
    ++failures;
  } else {
    Pump(1000);
    g_png_done = false;
    g_host->CapturePreview(3);
    Wait(20000, [] { return g_png_done.load(); });
    long blue = g_png.empty() ? -1 : PngPixel(g_png, -1, -1, &pw, &ph);
    if (IsColor(blue, 0x0000ff)) {
      wprintf(L"PASS  webview2: a page served by WebResourceRequested (deferred), blue\n");
    } else {
      wprintf(L"FAIL  webview2: the served page shows 0x%06lx\n", blue);
      ++failures;
    }
  }

  failures += CorsExperiment();

  g_host->Destroy();
  Pump(500);
  DestroyWindow(hwnd);
  return failures == 0 ? 0 : 1;
}
