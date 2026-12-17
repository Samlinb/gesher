// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0

// Gesher (devices track): Windows' Share UI through its ABI (share_win.h,
// docs/windows-share.md).
//
// IDataTransferManagerInterop::GetForWindow / ShowShareUIForWindow are the
// desktop forms of DataTransferManager.GetForCurrentView / ShowShareUI
// ("except that you specify a window"). The window is a transparent anchor
// owned by the application's window and created on this module's STA thread,
// so DataRequested arrives on the thread that owns the window.

#include "share_win.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <new>
#include <utility>

#include "../windows/dialog_owner.h"
#include "share_abi.h"
#include "winrt.h"

namespace gesher::devices::share {

using namespace abi;
using winrt::IAsyncOperation;

struct Content {
  Payload payload;
  std::vector<IStorageItem*> items;
  // The preview image, only ever the package's Thumbnail; null without one.
  IRandomAccessStreamReference* preview = nullptr;
  Content() = default;
  Content(const Content&) = delete;
  Content& operator=(const Content&) = delete;
  ~Content() {
    for (IStorageItem* item : items) item->Release();
    winrt::Release(preview);
  }
};

namespace {

constexpr wchar_t kDataTransferManager[] =
    L"Windows.ApplicationModel.DataTransfer.DataTransferManager";
constexpr wchar_t kHtmlFormatHelper[] = L"Windows.ApplicationModel.DataTransfer.HtmlFormatHelper";
constexpr wchar_t kStorageFile[] = L"Windows.Storage.StorageFile";
constexpr wchar_t kStreamReference[] = L"Windows.Storage.Streams.RandomAccessStreamReference";
constexpr wchar_t kAnchorClass[] = L"GesherShareAnchor";
constexpr wchar_t kShareFailed[] = L"This content could not be shared.";
constexpr DWORD kResolveMs = 30 * 1000;
constexpr UINT kEventMessage = WM_APP + 0x51;  // wParam: Event, or kStop; lParam: package id
constexpr WPARAM kStop = 0x100;

bool Same(REFIID a, REFIID b) { return IsEqualGUID(a, b) != FALSE; }

// An HSTRING owned for one call.
class String {
 public:
  explicit String(const std::wstring& s) { hr_ = winrt::CreateString(s.data(), s.size(), &s_); }
  ~String() { winrt::DeleteString(s_); }
  String(const String&) = delete;
  String& operator=(const String&) = delete;
  HRESULT hr() const { return hr_; }
  HSTRING get() const { return s_; }

 private:
  HSTRING s_ = nullptr;
  HRESULT hr_ = E_FAIL;
};

// The IInspectable/IAgileObject boilerplate of Gesher's own immutable objects.
template <typename Self, typename Interface>
class Object : public Interface {
 public:
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG left = --refs_;
    if (left == 0) delete static_cast<Self*>(this);
    return left;
  }

 protected:
  virtual ~Object() = default;
  // `iid` is this object's interface; IAgileObject: free-threaded, never marshaled.
  HRESULT Query(REFIID riid, REFIID iid, bool inspectable, void** out) {
    if (out == nullptr) return E_POINTER;
    if (Same(riid, IID_IUnknown) || Same(riid, iid) || Same(riid, IID_IAgileObject) ||
        (inspectable && Same(riid, IID_IInspectable))) {
      *out = static_cast<Interface*>(this);
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }

 private:
  std::atomic<ULONG> refs_{1};
};

template <typename Self, typename Interface>
class Inspectable : public Object<Self, Interface> {
 public:
  HRESULT STDMETHODCALLTYPE GetIids(ULONG* count, IID** iids) override {
    *count = 0;
    *iids = nullptr;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING* name) override {
    *name = nullptr;
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GetTrustLevel(int* level) override {
    *level = 0;  // BaseTrust
    return S_OK;
  }
};

// IIterator<IStorageItem> over the resolved items.
class ItemIterator final : public Inspectable<ItemIterator, IIterator<IStorageItem*>> {
 public:
  explicit ItemIterator(std::shared_ptr<const Content> content) : content_(std::move(content)) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
    return this->Query(riid, IID_IIterator_IStorageItem, true, out);
  }
  HRESULT STDMETHODCALLTYPE get_Current(IStorageItem** value) override {
    std::lock_guard<std::mutex> lock(mutex_);
    *value = nullptr;
    if (at_ >= content_->items.size()) return E_BOUNDS;
    *value = content_->items[at_];
    (*value)->AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_HasCurrent(boolean_t* value) override {
    std::lock_guard<std::mutex> lock(mutex_);
    *value = at_ < content_->items.size();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE MoveNext(boolean_t* value) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (at_ < content_->items.size()) ++at_;
    *value = at_ < content_->items.size();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetMany(UINT32 capacity, IStorageItem** items, UINT32* count) override {
    std::lock_guard<std::mutex> lock(mutex_);
    UINT32 n = 0;
    while (n < capacity && at_ < content_->items.size()) {
      items[n] = content_->items[at_++];
      items[n++]->AddRef();
    }
    *count = n;
    return S_OK;
  }

 private:
  std::shared_ptr<const Content> content_;
  std::mutex mutex_;
  size_t at_ = 0;
};

// IIterable<IStorageItem>, the argument of DataPackage.SetStorageItems.
class ItemList final : public Inspectable<ItemList, IIterable<IStorageItem*>> {
 public:
  explicit ItemList(std::shared_ptr<const Content> content) : content_(std::move(content)) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
    return this->Query(riid, IID_IIterable_IStorageItem, true, out);
  }
  HRESULT STDMETHODCALLTYPE First(IIterator<IStorageItem*>** value) override {
    *value = new (std::nothrow) ItemIterator(content_);
    return *value != nullptr ? S_OK : E_OUTOFMEMORY;
  }

 private:
  std::shared_ptr<const Content> content_;
};

// A DataPackage event handler: reports `event` for package `id` to the sink.
class PackageHandler final : public Object<PackageHandler, ITypedEventHandler> {
 public:
  PackageHandler(REFIID iid, std::shared_ptr<Sink> sink, int event, unsigned id)
      : iid_(iid), sink_(std::move(sink)), event_(event), id_(id) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
    return this->Query(riid, iid_, false, out);
  }
  HRESULT STDMETHODCALLTYPE Invoke(IInspectable*, IInspectable*) override {
    if (sink_) sink_->On(event_, id_);
    return S_OK;
  }

 private:
  IID iid_;
  std::shared_ptr<Sink> sink_;
  int event_;
  unsigned id_;
};

HRESULT Watch(IDataPackage* package, unsigned id, std::shared_ptr<Sink> sink) {
  // ShareCompleted (UniversalApiContract 4) and ShareCanceled (10) are absent
  // on older Windows; Destroyed and the session's bound still end the share.
  EventRegistrationToken token{};
  HRESULT hr = S_OK;
  IDataPackage3* package3 = nullptr;
  if (SUCCEEDED(package->QueryInterface(IID_IDataPackage3, reinterpret_cast<void**>(&package3)))) {
    auto* handler = new (std::nothrow) PackageHandler(IID_ShareCompletedHandler, sink, kCompleted, id);
    hr = handler == nullptr ? E_OUTOFMEMORY : package3->add_ShareCompleted(handler, &token);
    if (handler != nullptr) handler->Release();
    package3->Release();
    if (FAILED(hr)) return hr;
  }
  IDataPackage4* package4 = nullptr;
  if (SUCCEEDED(package->QueryInterface(IID_IDataPackage4, reinterpret_cast<void**>(&package4)))) {
    auto* handler = new (std::nothrow) PackageHandler(IID_DataPackageHandler, sink, kCanceled, id);
    hr = handler == nullptr ? E_OUTOFMEMORY : package4->add_ShareCanceled(handler, &token);
    if (handler != nullptr) handler->Release();
    package4->Release();
    if (FAILED(hr)) return hr;
  }
  auto* handler = new (std::nothrow) PackageHandler(IID_DataPackageHandler, sink, kReleased, id);
  hr = handler == nullptr ? E_OUTOFMEMORY : package->add_Destroyed(handler, &token);
  if (handler != nullptr) handler->Release();
  return hr;
}

class DataRequestedHandler final : public Object<DataRequestedHandler, ITypedEventHandler> {
 public:
  DataRequestedHandler(std::shared_ptr<const Content> content, std::shared_ptr<Sink> sink)
      : content_(std::move(content)), sink_(std::move(sink)) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
    return this->Query(riid, IID_DataRequestedHandler, false, out);
  }
  HRESULT STDMETHODCALLTYPE Invoke(IInspectable*, IInspectable* args) override {
    if (args == nullptr) return E_INVALIDARG;
    IDataRequestedEventArgs* event = nullptr;
    HRESULT hr = args->QueryInterface(IID_IDataRequestedEventArgs, reinterpret_cast<void**>(&event));
    if (FAILED(hr)) return hr;
    IDataRequest* request = nullptr;
    hr = event->get_Request(&request);
    event->Release();
    if (FAILED(hr)) return hr;
    if (request == nullptr) return E_POINTER;
    const unsigned id = ++requests_;  // this request's package, for its events
    IInspectable* data = nullptr;
    hr = request->get_Data(&data);
    IDataPackage* package = nullptr;
    if (SUCCEEDED(hr) && data != nullptr) {
      hr = data->QueryInterface(IID_IDataPackage, reinterpret_cast<void**>(&package));
    } else if (SUCCEEDED(hr)) {
      hr = E_POINTER;
    }
    winrt::Release(data);
    HRESULT preview = S_OK;
    if (SUCCEEDED(hr)) hr = Fill(content_, package, &preview);
    // The package is filled without its preview; the share itself goes on.
    if (SUCCEEDED(hr) && FAILED(preview) && sink_) sink_->On(kPreviewFailed, id);
    if (SUCCEEDED(hr) && sink_) hr = Watch(package, id, sink_);
    // Posted while this call still holds the package, so before its Destroyed.
    if (SUCCEEDED(hr) && sink_) sink_->On(kRequested, id);
    if (FAILED(hr)) {
      // The Share UI then shows Windows' failure text instead of empty targets.
      String text(kShareFailed);
      if (SUCCEEDED(text.hr())) request->FailWithDisplayText(text.get());
      // This package's Destroyed is not watched; unless another package is
      // live, the session ends like a dismissed share instead of waiting for
      // the 30-minute limit.
      if (sink_) sink_->On(kRequestFailed, id);
    }
    winrt::Release(package);
    request->Release();
    return hr;
  }

 private:
  std::shared_ptr<const Content> content_;
  std::shared_ptr<Sink> sink_;
  std::atomic<unsigned> requests_{0};
};

bool VisibleWindowStation() {
  USEROBJECTFLAGS flags = {};
  DWORD bytes = 0;
  HWINSTA station = GetProcessWindowStation();
  return station != nullptr &&
         GetUserObjectInformationW(station, UOI_FLAGS, &flags, sizeof(flags), &bytes) &&
         (flags.dwFlags & WSF_VISIBLE) != 0;
}

LRESULT CALLBACK AnchorProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
  if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
  if (message == WM_NCHITTEST) return HTTRANSPARENT;
  return DefWindowProcW(window, message, wparam, lparam);
}

ATOM AnchorClass() {
  static ATOM atom = [] {
    WNDCLASSEXW c = {};
    c.cbSize = sizeof(c);
    c.lpfnWndProc = AnchorProc;
    c.hInstance = GetModuleHandleW(nullptr);
    c.lpszClassName = kAnchorClass;
    return RegisterClassExW(&c);
  }();
  return atom;
}

// Posts the events to the anchor window while it exists.
class WindowSink final : public Sink {
 public:
  void Attach(HWND window) {
    std::lock_guard<std::mutex> lock(mutex_);
    window_ = window;
  }
  void Detach() {
    std::lock_guard<std::mutex> lock(mutex_);
    window_ = nullptr;
  }
  void On(int event, unsigned package) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (window_ != nullptr) {
      PostMessageW(window_, kEventMessage, static_cast<WPARAM>(event), static_cast<LPARAM>(package));
    }
  }

 private:
  std::mutex mutex_;
  HWND window_ = nullptr;
};

}  // namespace

struct Session {
  Payload payload;
  DWORD owner_pid = 0;
  std::shared_ptr<WindowSink> sink = std::make_shared<WindowSink>();
  std::mutex mutex;
  std::condition_variable changed;
  int state = kPreparing;
  HRESULT error = S_OK;
  HRESULT preview_error = S_OK;  // the first reason Windows was given no preview
  bool canceled = false;
  HANDLE thread = nullptr;

  void Publish(int next, HRESULT failure) {
    std::lock_guard<std::mutex> lock(mutex);
    state = next;
    error = failure;
    changed.notify_all();
  }
  bool Canceled() {
    std::lock_guard<std::mutex> lock(mutex);
    return canceled;
  }
  void NotePreview(HRESULT failure) {
    std::lock_guard<std::mutex> lock(mutex);
    if (SUCCEEDED(preview_error)) preview_error = failure;
  }
  void Run();
};

namespace {

// The StorageFile at `path` (an IInspectable of Windows.Storage.StorageFile),
// waiting no later than `deadline` (GetTickCount64).
HRESULT StorageFileAt(IStorageFileStatics* files, const std::wstring& path, ULONGLONG deadline,
                      IInspectable** file) {
  *file = nullptr;
  String name(path);
  HRESULT hr = name.hr();
  IInspectable* operation = nullptr;
  if (SUCCEEDED(hr)) hr = files->GetFileFromPathAsync(name.get(), &operation);
  if (SUCCEEDED(hr)) {
    const ULONGLONG now = GetTickCount64();
    hr = winrt::Wait(operation, now < deadline ? deadline - now : 0);
  }
  IAsyncOperation<IInspectable*>* typed = nullptr;
  if (SUCCEEDED(hr)) {
    hr = operation->QueryInterface(IID_IAsyncOperation_StorageFile, reinterpret_cast<void**>(&typed));
  }
  if (SUCCEEDED(hr)) hr = typed->GetResults(file);
  if (SUCCEEDED(hr) && *file == nullptr) hr = E_POINTER;
  winrt::Release(typed);
  winrt::Release(operation);
  return hr;
}

// The preview's stream reference over the StorageFile at `path`.
HRESULT PreviewAt(IStorageFileStatics* files, const std::wstring& path, ULONGLONG deadline,
                  IRandomAccessStreamReference** preview) {
  *preview = nullptr;
  IInspectable* file = nullptr;
  HRESULT hr = StorageFileAt(files, path, deadline, &file);
  IInspectable* storage_file = nullptr;
  if (SUCCEEDED(hr)) hr = file->QueryInterface(IID_IStorageFile, reinterpret_cast<void**>(&storage_file));
  IRandomAccessStreamReferenceStatics* references = nullptr;
  if (SUCCEEDED(hr)) {
    hr = winrt::GetActivationFactory(kStreamReference, IID_IRandomAccessStreamReferenceStatics,
                                     reinterpret_cast<void**>(&references));
  }
  if (SUCCEEDED(hr)) hr = references->CreateFromFile(storage_file, preview);
  if (SUCCEEDED(hr) && *preview == nullptr) hr = E_POINTER;
  winrt::Release(references);
  winrt::Release(storage_file);
  winrt::Release(file);
  return hr;
}

}  // namespace

HRESULT Resolve(const Payload& payload, std::shared_ptr<const Content>* out,
                HRESULT* preview_error) {
  out->reset();
  if (preview_error != nullptr) *preview_error = S_OK;
  auto content = std::make_shared<Content>();
  content->payload = payload;
  if (payload.title.empty()) return E_INVALIDARG;  // "Setting this property is mandatory."
  if (!payload.files.empty() || !payload.preview.empty()) {
    IStorageFileStatics* files = nullptr;
    HRESULT hr = winrt::GetActivationFactory(kStorageFile, IID_IStorageFileStatics,
                                             reinterpret_cast<void**>(&files));
    if (FAILED(hr) && payload.files.empty()) {
      // Only the preview needed it: share without the preview.
      if (preview_error != nullptr) *preview_error = hr;
      *out = std::move(content);
      return S_OK;
    }
    if (FAILED(hr)) return hr;
    const ULONGLONG deadline = GetTickCount64() + kResolveMs;
    for (const std::wstring& path : payload.files) {
      IInspectable* file = nullptr;
      hr = StorageFileAt(files, path, deadline, &file);
      IStorageItem* item = nullptr;
      if (SUCCEEDED(hr)) hr = file->QueryInterface(IID_IStorageItem, reinterpret_cast<void**>(&item));
      winrt::Release(file);
      if (FAILED(hr)) {
        files->Release();
        return hr;
      }
      content->items.push_back(item);
    }
    if (!payload.preview.empty()) {
      // A preview that does not resolve leaves the share without it, never fails it.
      HRESULT preview = PreviewAt(files, payload.preview, deadline, &content->preview);
      if (FAILED(preview)) {
        winrt::Release(content->preview);
        content->preview = nullptr;
      }
      if (preview_error != nullptr) *preview_error = preview;
    }
    files->Release();
  }
  *out = std::move(content);
  return S_OK;
}

HRESULT Fill(const std::shared_ptr<const Content>& content, IUnknown* data_package,
             HRESULT* preview_error) {
  if (preview_error != nullptr) *preview_error = S_OK;
  if (data_package == nullptr || !content) return E_POINTER;
  IDataPackage* package = nullptr;
  HRESULT hr = data_package->QueryInterface(IID_IDataPackage, reinterpret_cast<void**>(&package));
  if (FAILED(hr)) return hr;
  const Payload& payload = content->payload;
  IDataPackagePropertySet* properties = nullptr;
  hr = package->get_Properties(&properties);
  if (SUCCEEDED(hr) && properties == nullptr) hr = E_POINTER;
  if (SUCCEEDED(hr)) {
    String title(payload.title);
    hr = title.hr();
    if (SUCCEEDED(hr)) hr = properties->put_Title(title.get());
  }
  if (SUCCEEDED(hr) && content->preview != nullptr) {
    // The package's thumbnail, not one of its formats: the Share UI shows it
    // and the target may read it (Data.Properties.Thumbnail), but it is never
    // a file or bitmap. Without it the package is still complete.
    HRESULT preview = properties->put_Thumbnail(content->preview);
    if (preview_error != nullptr) *preview_error = preview;
  }
  winrt::Release(properties);
  if (SUCCEEDED(hr) && payload.has_text) {
    String text(payload.text);
    hr = text.hr();
    if (SUCCEEDED(hr)) hr = package->SetText(text.get());
  }
  if (SUCCEEDED(hr) && payload.has_html) {
    // SetHtmlFormat takes the clipboard HTML format; the helper wraps the fragment.
    IHtmlFormatHelperStatics* helper = nullptr;
    hr = winrt::GetActivationFactory(kHtmlFormatHelper, IID_IHtmlFormatHelperStatics,
                                     reinterpret_cast<void**>(&helper));
    HSTRING format = nullptr;
    if (SUCCEEDED(hr)) {
      String fragment(payload.html);
      hr = fragment.hr();
      if (SUCCEEDED(hr)) hr = helper->CreateHtmlFormat(fragment.get(), &format);
    }
    if (SUCCEEDED(hr)) hr = package->SetHtmlFormat(format);
    winrt::DeleteString(format);
    winrt::Release(helper);
  }
  if (SUCCEEDED(hr) && !content->items.empty()) {
    // The items are the shared copies: Windows targets get read-only access.
    auto* list = new (std::nothrow) ItemList(content);
    hr = list == nullptr ? E_OUTOFMEMORY : package->SetStorageItems(list, TRUE);
    winrt::Release(list);
  }
  package->Release();
  return hr;
}

HRESULT CreateDataRequestedHandler(std::shared_ptr<const Content> content,
                                   std::shared_ptr<Sink> sink, IUnknown** handler) {
  *handler = nullptr;
  if (!content) return E_INVALIDARG;
  auto* made = new (std::nothrow) DataRequestedHandler(std::move(content), std::move(sink));
  if (made == nullptr) return E_OUTOFMEMORY;
  *handler = made;
  return S_OK;
}

bool Available() {
  if (!VisibleWindowStation()) return false;
  IDataTransferManagerStatics2* statics = nullptr;
  if (FAILED(winrt::GetActivationFactory(kDataTransferManager, IID_IDataTransferManagerStatics2,
                                         reinterpret_cast<void**>(&statics)))) {
    return false;
  }
  boolean_t supported = 0;
  HRESULT hr = statics->IsSupported(&supported);
  statics->Release();
  if (FAILED(hr) || !supported) return false;
  IDataTransferManagerInterop* interop = nullptr;
  if (FAILED(winrt::GetActivationFactory(kDataTransferManager, IID_IDataTransferManagerInterop,
                                         reinterpret_cast<void**>(&interop)))) {
    return false;
  }
  interop->Release();
  return true;
}

void Session::Run() {
  HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  bool initialized = SUCCEEDED(hr);
  if (hr == RPC_E_CHANGED_MODE) hr = S_OK;
  std::shared_ptr<const Content> content;
  HRESULT preview = S_OK;
  if (SUCCEEDED(hr)) hr = Resolve(payload, &content, &preview);
  if (FAILED(preview)) NotePreview(preview);
  if (SUCCEEDED(hr) && Canceled()) hr = E_ABORT;
  HWND anchor = nullptr;
  if (SUCCEEDED(hr) && AnchorClass() == 0) hr = HRESULT_FROM_WIN32(GetLastError());
  if (SUCCEEDED(hr)) {
    // The app's top-level window, found as for every system-server dialog.
    HWND owner = GesherDialogOwner(owner_pid);
    RECT bounds = {};
    if (owner == nullptr || !GetWindowRect(owner, &bounds)) {
      SystemParametersInfoW(SPI_GETWORKAREA, 0, &bounds, 0);
    }
    // Transparent to input and to sight: the Share UI is the only visible part.
    anchor = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT, kAnchorClass,
                             L"", WS_POPUP, bounds.left, bounds.top, bounds.right - bounds.left,
                             bounds.bottom - bounds.top, owner, nullptr, GetModuleHandleW(nullptr),
                             nullptr);
    if (anchor == nullptr) {
      hr = HRESULT_FROM_WIN32(GetLastError());
    } else {
      SetLayeredWindowAttributes(anchor, 0, 0, LWA_ALPHA);
      ShowWindow(anchor, SW_SHOWNOACTIVATE);
      sink->Attach(anchor);
    }
  }
  IDataTransferManagerInterop* interop = nullptr;
  IDataTransferManager* manager = nullptr;
  IUnknown* handler = nullptr;
  EventRegistrationToken token{};
  bool registered = false;
  if (SUCCEEDED(hr)) {
    hr = winrt::GetActivationFactory(kDataTransferManager, IID_IDataTransferManagerInterop,
                                     reinterpret_cast<void**>(&interop));
  }
  if (SUCCEEDED(hr)) {
    hr = interop->GetForWindow(anchor, IID_IDataTransferManager, reinterpret_cast<void**>(&manager));
  }
  if (SUCCEEDED(hr)) hr = CreateDataRequestedHandler(content, sink, &handler);
  if (SUCCEEDED(hr)) registered = SUCCEEDED(hr = manager->add_DataRequested(handler, &token));
  if (SUCCEEDED(hr) && Canceled()) hr = E_ABORT;
  if (SUCCEEDED(hr)) hr = interop->ShowShareUIForWindow(anchor);
  if (SUCCEEDED(hr)) {
    Publish(kShowing, S_OK);
    const ULONGLONG deadline = GetTickCount64() + kMaxShareMs;
    ShareEnd end;
    bool done = false;
    while (!done) {
      // Until the earlier of the 30-minute limit and a dismissal's grace period.
      const ULONGLONG until = end.Deadline() < deadline ? end.Deadline() : deadline;
      const ULONGLONG now = GetTickCount64();
      if (now >= until) break;
      const DWORD wait = static_cast<DWORD>(until - now);
      MsgWaitForMultipleObjectsEx(0, nullptr, wait, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
      MSG message;
      while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
        if (message.message == WM_QUIT) {
          done = true;
          break;
        }
        if (message.hwnd == anchor && message.message == kEventMessage &&
            message.wParam == static_cast<WPARAM>(kPreviewFailed)) {
          // put_Thumbnail failed (its HRESULT is not carried by the event); the
          // package was filled without the preview.
          NotePreview(E_FAIL);
          continue;
        }
        if (message.hwnd == anchor && message.message == kEventMessage) {
          // kStop ends at once. Windows' events end the share only once it is
          // over (ShareEnd): an earlier package's Destroyed does not, and
          // ShareCanceled at most starts the grace period, once no package
          // is live.
          if (message.wParam == kStop ||
              end.On(static_cast<int>(message.wParam), static_cast<unsigned>(message.lParam),
                     GetTickCount64())) {
            done = true;
          }
          continue;
        }
        TranslateMessage(&message);
        DispatchMessageW(&message);
      }
    }
  }
  sink->Detach();
  if (registered) manager->remove_DataRequested(token);
  winrt::Release(handler);
  winrt::Release(manager);
  winrt::Release(interop);
  if (anchor != nullptr) DestroyWindow(anchor);
  content.reset();  // releases the StorageFiles and the preview before the owner removes the copies
  if (initialized) CoUninitialize();
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (state == kShowing) {
      state = kEnded;
    } else {
      state = kFailed;
      error = FAILED(hr) ? hr : E_FAIL;
    }
    changed.notify_all();
  }
}

Session* Start(Payload payload, DWORD owner_pid) {
  auto* session = new (std::nothrow) Session();
  if (session == nullptr) return nullptr;
  session->payload = std::move(payload);
  session->owner_pid = owner_pid;
  // std::thread terminates this exception-free process on resource exhaustion.
  session->thread = CreateThread(nullptr, 0, [](void* value) -> DWORD {
    static_cast<Session*>(value)->Run();
    return 0;
  }, session, 0, nullptr);
  if (session->thread == nullptr) {
    delete session;
    return nullptr;
  }
  return session;
}

int Await(Session* session, int seen, DWORD timeout_ms, HRESULT* error, HRESULT* preview_error) {
  std::unique_lock<std::mutex> lock(session->mutex);
  session->changed.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                            [&] { return session->state != seen; });
  if (error != nullptr) *error = session->error;
  if (preview_error != nullptr) *preview_error = session->preview_error;
  return session->state;
}

void Cancel(Session* session) {
  {
    std::lock_guard<std::mutex> lock(session->mutex);
    session->canceled = true;
  }
  session->sink->On(static_cast<int>(kStop), 0);  // no package
}

void Release(Session* session) {
  if (session == nullptr) return;
  WaitForSingleObject(session->thread, INFINITE);
  CloseHandle(session->thread);
  delete session;
}

}  // namespace gesher::devices::share
