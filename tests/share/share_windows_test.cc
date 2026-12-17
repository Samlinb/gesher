// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0

// Gesher: Windows host checks of the production Share natives without UI
// (docs/windows-share.md). ShowShareUIForWindow needs an interactive user;
// these checks run everything up to it: StorageFile resolution, the real
// DataRequested handler filling a real DataPackage (also a text share whose
// image is only the package's Thumbnail), failure reporting, and a session
// that fails before UI with its thread, window and files released.
// Only DataRequestedEventArgs/DataRequest, which Windows creates, are fixtures.
//
// cl /nologo /std:c++17 /EHsc /W4 /WX tests\share\share_windows_test.cc
//    compat\devices\share_win.cc compat\devices\winrt.cc /Icompat\devices
//    ole32.lib user32.lib uuid.lib

#include <windows.h>

#include <stdio.h>
#include <string.h>

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "share_abi.h"
#include "share_win.h"
#include "winrt.h"

namespace share = gesher::devices::share;
namespace abi = gesher::devices::share::abi;
namespace winrt = gesher::devices::winrt;

namespace {

int failures = 0;
int checks = 0;

void Check(bool ok, const char* what) {
  ++checks;
  if (!ok) {
    ++failures;
    printf("FAIL: %s\n", what);
  }
}

template <typename Interface>
class Fixture : public Interface {
 public:
  ULONG STDMETHODCALLTYPE AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&refs_));
  }
  ULONG STDMETHODCALLTYPE Release() override {
    const auto left = static_cast<ULONG>(InterlockedDecrement(&refs_));
    if (left == 0) delete this;
    return left;
  }
  HRESULT STDMETHODCALLTYPE GetIids(ULONG* count, IID** iids) override {
    *count = 0;
    *iids = nullptr;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetRuntimeClassName(winrt::HSTRING* name) override {
    *name = nullptr;
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GetTrustLevel(int* level) override {
    *level = 0;
    return S_OK;
  }
  virtual ~Fixture() = default;

 protected:
  HRESULT Answer(REFIID riid, REFIID iid, void** out) {
    if (IsEqualGUID(riid, IID_IUnknown) || IsEqualGUID(riid, abi::IID_IInspectable) ||
        IsEqualGUID(riid, iid)) {
      *out = static_cast<Interface*>(this);
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }

 private:
  LONG refs_ = 1;
};

// The DataRequest Windows passes: hands out `data` (may be null).
class Request final : public Fixture<abi::IDataRequest> {
 public:
  explicit Request(winrt::IInspectable* data) : data_(data) {
    if (data_ != nullptr) data_->AddRef();
  }
  ~Request() override { winrt::Release(data_); }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
    return Answer(riid, abi::IID_IDataRequest, out);
  }
  HRESULT STDMETHODCALLTYPE get_Data(winrt::IInspectable** value) override {
    *value = data_;
    if (data_ != nullptr) data_->AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE put_Data(winrt::IInspectable*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_Deadline(int64_t* value) override {
    *value = 0;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE FailWithDisplayText(winrt::HSTRING text) override {
    failed_text = winrt::StringOf(text);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetDeferral(winrt::IInspectable** deferral) override {
    *deferral = nullptr;
    return E_NOTIMPL;
  }
  std::wstring failed_text;

 private:
  winrt::IInspectable* data_;
};

class Args final : public Fixture<abi::IDataRequestedEventArgs> {
 public:
  explicit Args(Request* request) : request_(request) { request_->AddRef(); }
  ~Args() override { request_->Release(); }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
    return Answer(riid, abi::IID_IDataRequestedEventArgs, out);
  }
  HRESULT STDMETHODCALLTYPE get_Request(abi::IDataRequest** value) override {
    *value = request_;
    request_->AddRef();
    return S_OK;
  }

 private:
  Request* request_;
};

// Records the events and their package ids in the order reported, from any
// thread.
class RecordingSink final : public share::Sink {
 public:
  void On(int event, unsigned package) override {
    std::lock_guard<std::mutex> lock(mutex_);
    events_.push_back(event);
    packages_.push_back(package);
  }
  std::vector<int> Events() {
    std::lock_guard<std::mutex> lock(mutex_);
    return events_;
  }
  std::vector<unsigned> Packages() {
    std::lock_guard<std::mutex> lock(mutex_);
    return packages_;
  }

 private:
  std::mutex mutex_;
  std::vector<int> events_;
  std::vector<unsigned> packages_;
};

// Waits up to `timeout_ms`, pumping this thread's messages, for `sink` to
// have reported exactly `expected` events (fewer: keeps waiting).
bool Reported(RecordingSink& sink, const std::vector<int>& expected, DWORD timeout_ms) {
  const ULONGLONG deadline = GetTickCount64() + timeout_ms;
  for (;;) {
    const std::vector<int> events = sink.Events();
    if (events.size() >= expected.size() || GetTickCount64() >= deadline) return events == expected;
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
    Sleep(10);
  }
}

// The value of an IAsyncOperation<HSTRING>.
std::wstring StringResult(winrt::IInspectable* operation, HRESULT* hr) {
  std::wstring value;
  *hr = winrt::Wait(operation, 10000);
  winrt::IAsyncOperation<winrt::HSTRING>* typed = nullptr;
  if (SUCCEEDED(*hr)) {
    *hr = operation->QueryInterface(abi::IID_IAsyncOperation_HSTRING,
                                    reinterpret_cast<void**>(&typed));
  }
  winrt::HSTRING result = nullptr;
  if (SUCCEEDED(*hr)) *hr = typed->GetResults(&result);
  value = winrt::StringOf(result);
  winrt::DeleteString(result);
  winrt::Release(typed);
  return value;
}

// Windows.ApplicationModel.DataTransfer.StandardDataFormats' statics; IID and vtable
// order from the SDK metadata (llvm-mingw windows.applicationmodel.datatransfer.h).
struct IStandardDataFormatsStatics : public winrt::IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_Text(winrt::HSTRING* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Uri(winrt::HSTRING* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Html(winrt::HSTRING* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Rtf(winrt::HSTRING* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Bitmap(winrt::HSTRING* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_StorageItems(winrt::HSTRING* value) = 0;
};
constexpr IID IID_IStandardDataFormatsStatics = {
    0x7ed681a1, 0xa880, 0x40c9, {0xb4, 0xed, 0x0b, 0xee, 0x1e, 0x15, 0xf5, 0x49}};

// The format names as Windows defines them, so no literal decides the check.
struct Formats {
  std::wstring text, uri, html, bitmap, storage_items;
};

bool StandardFormats(Formats* formats) {
  IStandardDataFormatsStatics* statics = nullptr;
  HRESULT hr = winrt::GetActivationFactory(L"Windows.ApplicationModel.DataTransfer.StandardDataFormats",
                                           IID_IStandardDataFormatsStatics,
                                           reinterpret_cast<void**>(&statics));
  if (FAILED(hr)) return false;
  auto read = [&](HRESULT (STDMETHODCALLTYPE IStandardDataFormatsStatics::*get)(winrt::HSTRING*),
                  std::wstring* out) {
    winrt::HSTRING value = nullptr;
    if (SUCCEEDED(hr)) hr = (statics->*get)(&value);
    if (SUCCEEDED(hr)) *out = winrt::StringOf(value);
    winrt::DeleteString(value);
  };
  read(&IStandardDataFormatsStatics::get_Text, &formats->text);
  read(&IStandardDataFormatsStatics::get_Uri, &formats->uri);
  read(&IStandardDataFormatsStatics::get_Html, &formats->html);
  read(&IStandardDataFormatsStatics::get_Bitmap, &formats->bitmap);
  read(&IStandardDataFormatsStatics::get_StorageItems, &formats->storage_items);
  statics->Release();
  return SUCCEEDED(hr);
}

// StorageFile reports long paths; GetTempPathW may give an 8.3 short form.
std::wstring LongPath(const std::wstring& path) {
  wchar_t buffer[MAX_PATH];
  DWORD length = GetLongPathNameW(path.c_str(), buffer, MAX_PATH);
  return length > 0 && length < MAX_PATH ? std::wstring(buffer, length) : path;
}

bool Contains(abi::IDataPackageView* view, const wchar_t* format) {
  winrt::HSTRING name = nullptr;
  if (FAILED(winrt::CreateString(format, wcslen(format), &name))) return false;
  abi::boolean_t present = 0;
  HRESULT hr = view->Contains(name, &present);
  winrt::DeleteString(name);
  return SUCCEEDED(hr) && present;
}

bool Contains(abi::IDataPackageView* view, const std::wstring& format) {
  return Contains(view, format.c_str());
}

std::wstring TempFile(const wchar_t* name, const char* bytes) {
  wchar_t directory[MAX_PATH];
  GetTempPathW(MAX_PATH, directory);
  std::wstring path = std::wstring(directory) + name;
  HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return std::wstring();
  DWORD written = 0;
  WriteFile(file, bytes, static_cast<DWORD>(strlen(bytes)), &written, nullptr);
  CloseHandle(file);
  return path;
}

void FilledPackage() {
  std::wstring path = TempFile(L"gesher-share-check.txt", "Gesher share fixture\n");
  Check(!path.empty(), "Fixture file is created");
  share::Payload payload;
  payload.title = L"Fixture subject";
  payload.has_text = true;
  payload.text = L"Shared text \u05e9\u05dc\u05d5\u05dd";
  payload.has_html = true;
  payload.html = L"<b>Shared</b> HTML";
  payload.files.push_back(path);
  std::shared_ptr<const share::Content> content;
  HRESULT hr = share::Resolve(payload, &content);
  Check(SUCCEEDED(hr) && content, "Files resolve as StorageFiles");
  if (FAILED(hr)) {
    printf("Resolve: 0x%08lx\n", static_cast<unsigned long>(hr));
    return;
  }
  winrt::IInspectable* package = nullptr;
  hr = winrt::ActivateInstance(L"Windows.ApplicationModel.DataTransfer.DataPackage", &package);
  Check(SUCCEEDED(hr) && package != nullptr, "A real DataPackage is activated");
  if (FAILED(hr)) return;
  auto sink = std::make_shared<RecordingSink>();
  IUnknown* handler = nullptr;
  hr = share::CreateDataRequestedHandler(content, sink, &handler);
  Check(SUCCEEDED(hr), "Handler is created");
  abi::ITypedEventHandler* typed = nullptr;
  hr = handler->QueryInterface(abi::IID_DataRequestedHandler, reinterpret_cast<void**>(&typed));
  Check(SUCCEEDED(hr), "Handler answers TypedEventHandler<DataTransferManager, DataRequestedEventArgs>");
  auto* request = new Request(package);
  auto* args = new Args(request);
  hr = typed->Invoke(nullptr, args);
  Check(SUCCEEDED(hr) && request->failed_text.empty(), "DataRequested fills the package");
  Check(sink->Events() == std::vector<int>{share::kRequested},
        "A filled package is reported once its Destroyed is watched");

  abi::IDataPackage* data = nullptr;
  winrt::IInspectable* view_object = nullptr;
  abi::IDataPackageView* view = nullptr;
  hr = package->QueryInterface(abi::IID_IDataPackage, reinterpret_cast<void**>(&data));
  if (SUCCEEDED(hr)) hr = data->GetView(&view_object);
  if (SUCCEEDED(hr)) {
    hr = view_object->QueryInterface(abi::IID_IDataPackageView, reinterpret_cast<void**>(&view));
  }
  Check(SUCCEEDED(hr), "The package has a view");
  if (SUCCEEDED(hr)) {
    Formats formats;
    Check(StandardFormats(&formats), "Windows names its standard data formats");
    Check(Contains(view, formats.text) && Contains(view, formats.html) &&
              Contains(view, formats.storage_items) && !Contains(view, formats.uri) &&
              !Contains(view, formats.bitmap),
          "Exactly the supplied formats are present (no URI or bitmap is invented)");
    winrt::IInspectable* properties = nullptr;
    abi::IDataPackagePropertySetView* titled = nullptr;
    HRESULT p = view->get_Properties(&properties);
    if (SUCCEEDED(p)) {
      p = properties->QueryInterface(abi::IID_IDataPackagePropertySetView,
                                     reinterpret_cast<void**>(&titled));
    }
    winrt::HSTRING title = nullptr;
    if (SUCCEEDED(p)) p = titled->get_Title(&title);
    Check(SUCCEEDED(p) && winrt::StringOf(title) == L"Fixture subject", "Title is the payload title");
    winrt::DeleteString(title);
    winrt::Release(titled);
    winrt::Release(properties);

    winrt::IInspectable* operation = nullptr;
    HRESULT t = view->GetTextAsync(&operation);
    std::wstring text = SUCCEEDED(t) ? StringResult(operation, &t) : std::wstring();
    winrt::Release(operation);
    Check(SUCCEEDED(t) && text == payload.text, "Text is the payload text, unchanged");

    HRESULT h = view->GetHtmlFormatAsync(&operation);
    std::wstring html = SUCCEEDED(h) ? StringResult(operation, &h) : std::wstring();
    winrt::Release(operation);
    Check(SUCCEEDED(h) && html.find(L"Version:") != std::wstring::npos &&
              html.find(L"<b>Shared</b> HTML") != std::wstring::npos,
          "HTML is the payload fragment in the clipboard HTML format");

    HRESULT s = view->GetStorageItemsAsync(&operation);
    if (SUCCEEDED(s)) s = winrt::Wait(operation, 10000);
    winrt::IAsyncOperation<winrt::IInspectable*>* items_operation = nullptr;
    if (SUCCEEDED(s)) {
      s = operation->QueryInterface(abi::IID_IAsyncOperation_IVectorView_IStorageItem,
                                    reinterpret_cast<void**>(&items_operation));
    }
    winrt::IInspectable* items_object = nullptr;
    if (SUCCEEDED(s)) s = items_operation->GetResults(&items_object);
    abi::IVectorView<abi::IStorageItem*>* items = nullptr;
    if (SUCCEEDED(s)) {
      s = items_object->QueryInterface(abi::IID_IVectorView_IStorageItem,
                                       reinterpret_cast<void**>(&items));
    }
    UINT32 size = 0;
    if (SUCCEEDED(s)) s = items->get_Size(&size);
    abi::IStorageItem* item = nullptr;
    if (SUCCEEDED(s) && size == 1) s = items->GetAt(0, &item);
    winrt::HSTRING item_path = nullptr;
    if (SUCCEEDED(s) && item != nullptr) s = item->get_Path(&item_path);
    const std::wstring shared = winrt::StringOf(item_path);
    Check(SUCCEEDED(s) && size == 1 && _wcsicmp(LongPath(shared).c_str(), LongPath(path).c_str()) == 0,
          "The storage item is the shared copy");
    if (FAILED(s) || size != 1) printf("storage items: 0x%08lx, %u\n", static_cast<unsigned long>(s), size);
    winrt::DeleteString(item_path);
    winrt::Release(item);
    winrt::Release(items);
    winrt::Release(items_object);
    winrt::Release(items_operation);
    winrt::Release(operation);
  }
  winrt::Release(view);
  winrt::Release(view_object);
  winrt::Release(data);
  args->Release();
  request->Release();
  typed->Release();
  handler->Release();
  package->Release();  // the last reference: the package is destroyed
  Check(Reported(*sink, {share::kRequested, share::kReleased}, 5000),
        "The package reports kReleased after kRequested once its last reference is released");
  Check(sink->Packages() == std::vector<unsigned>{1, 1},
        "The package's events carry the id its request gave it");
  content.reset();
  Check(DeleteFileW(path.c_str()) != FALSE, "The copy can be removed once Windows released it");
}

// The value of an IAsyncOperation<T> whose result is an interface, as `iid`.
template <typename T>
HRESULT Result(winrt::IInspectable* operation, REFIID operation_iid, REFIID iid, T** value) {
  *value = nullptr;
  HRESULT hr = winrt::Wait(operation, 10000);
  winrt::IAsyncOperation<winrt::IInspectable*>* typed = nullptr;
  if (SUCCEEDED(hr)) hr = operation->QueryInterface(operation_iid, reinterpret_cast<void**>(&typed));
  winrt::IInspectable* result = nullptr;
  if (SUCCEEDED(hr)) hr = typed->GetResults(&result);
  if (SUCCEEDED(hr) && result == nullptr) hr = E_POINTER;
  if (SUCCEEDED(hr)) hr = result->QueryInterface(iid, reinterpret_cast<void**>(value));
  winrt::Release(result);
  winrt::Release(typed);
  return hr;
}

// Fills a real DataPackage through the production handler; returns its view.
abi::IDataPackageView* Filled(const std::shared_ptr<const share::Content>& content,
                              const std::shared_ptr<RecordingSink>& sink, winrt::IInspectable** package) {
  *package = nullptr;
  if (FAILED(winrt::ActivateInstance(L"Windows.ApplicationModel.DataTransfer.DataPackage", package))) {
    return nullptr;
  }
  IUnknown* handler = nullptr;
  abi::ITypedEventHandler* typed = nullptr;
  HRESULT hr = share::CreateDataRequestedHandler(content, sink, &handler);
  if (SUCCEEDED(hr)) hr = handler->QueryInterface(abi::IID_DataRequestedHandler, reinterpret_cast<void**>(&typed));
  auto* request = new Request(*package);
  auto* args = new Args(request);
  if (SUCCEEDED(hr)) hr = typed->Invoke(nullptr, args);
  if (SUCCEEDED(hr) && !request->failed_text.empty()) hr = E_FAIL;
  args->Release();
  request->Release();
  winrt::Release(typed);
  winrt::Release(handler);
  abi::IDataPackage* data = nullptr;
  winrt::IInspectable* view_object = nullptr;
  abi::IDataPackageView* view = nullptr;
  if (SUCCEEDED(hr)) hr = (*package)->QueryInterface(abi::IID_IDataPackage, reinterpret_cast<void**>(&data));
  if (SUCCEEDED(hr)) hr = data->GetView(&view_object);
  if (SUCCEEDED(hr)) {
    hr = view_object->QueryInterface(abi::IID_IDataPackageView, reinterpret_cast<void**>(&view));
  }
  winrt::Release(view_object);
  winrt::Release(data);
  return view;
}

// The view's Thumbnail property, or null.
abi::IRandomAccessStreamReference* Thumbnail(abi::IDataPackageView* view) {
  winrt::IInspectable* properties = nullptr;
  abi::IDataPackagePropertySetView* set = nullptr;
  abi::IRandomAccessStreamReference* thumbnail = nullptr;
  HRESULT hr = view->get_Properties(&properties);
  if (SUCCEEDED(hr)) {
    hr = properties->QueryInterface(abi::IID_IDataPackagePropertySetView, reinterpret_cast<void**>(&set));
  }
  if (SUCCEEDED(hr)) hr = set->get_Thumbnail(&thumbnail);
  winrt::Release(set);
  winrt::Release(properties);
  return SUCCEEDED(hr) ? thumbnail : nullptr;
}

// A text share with a preview image: Windows gets the text, and the image only
// as the package's Thumbnail (not a storage item or bitmap); the image file is
// removable once the package is released.
void PreviewPackage() {
  const char bytes[] = "Gesher preview image fixture";
  std::wstring image = TempFile(L"gesher-share-preview.png", bytes);
  Check(!image.empty(), "Preview fixture file is created");
  share::Payload payload;
  payload.title = L"Preview subject";
  payload.has_text = true;
  payload.text = L"https://example.com/shared";
  payload.preview = image;
  std::shared_ptr<const share::Content> content;
  HRESULT preview_error = E_FAIL;
  HRESULT hr = share::Resolve(payload, &content, &preview_error);
  Check(SUCCEEDED(hr) && content && preview_error == S_OK, "The preview resolves with the text");
  if (FAILED(hr) || !content) return;
  auto sink = std::make_shared<RecordingSink>();
  winrt::IInspectable* package = nullptr;
  abi::IDataPackageView* view = Filled(content, sink, &package);
  Check(view != nullptr, "DataRequested fills the package with the text and the preview");
  Check(sink->Events() == std::vector<int>{share::kRequested},
        "A package with its preview reports no preview failure");
  if (view != nullptr) {
    Formats formats;
    Check(StandardFormats(&formats), "Windows names its standard data formats");
    Check(Contains(view, formats.text) && !Contains(view, formats.storage_items) &&
              !Contains(view, formats.bitmap) && !Contains(view, formats.uri) &&
              !Contains(view, formats.html),
          "Only the text is a format of the package: the preview is no storage item or bitmap");
    winrt::IInspectable* operation = nullptr;
    HRESULT t = view->GetTextAsync(&operation);
    std::wstring text = SUCCEEDED(t) ? StringResult(operation, &t) : std::wstring();
    winrt::Release(operation);
    Check(SUCCEEDED(t) && text == payload.text, "The text is the payload text, unchanged");

    abi::IRandomAccessStreamReference* thumbnail = Thumbnail(view);
    Check(thumbnail != nullptr, "The preview is the package's Thumbnail");
    HRESULT r = thumbnail != nullptr ? thumbnail->OpenReadAsync(&operation) : E_POINTER;
    abi::IRandomAccessStream* stream = nullptr;
    if (SUCCEEDED(r)) {
      r = Result(operation, abi::IID_IAsyncOperation_IRandomAccessStreamWithContentType,
                 abi::IID_IRandomAccessStream, &stream);
    }
    UINT64 size = 0;
    if (SUCCEEDED(r)) r = stream->get_Size(&size);
    Check(SUCCEEDED(r) && size == sizeof(bytes) - 1, "The Thumbnail reads the preview file");
    if (FAILED(r)) printf("thumbnail: 0x%08lx\n", static_cast<unsigned long>(r));
    if (stream != nullptr) {
      winrt::IClosable* closable = nullptr;
      if (SUCCEEDED(stream->QueryInterface(winrt::IID_IClosable, reinterpret_cast<void**>(&closable)))) {
        closable->Close();
        closable->Release();
      }
    }
    winrt::Release(stream);
    winrt::Release(operation);
    winrt::Release(thumbnail);
  }
  winrt::Release(view);
  winrt::Release(package);
  Check(Reported(*sink, {share::kRequested, share::kReleased}, 5000),
        "The package with a preview is released like any other");
  content.reset();
  Check(DeleteFileW(image.c_str()) != FALSE, "The preview file can be removed once Windows released it");
}

// A preview that cannot be used never fails the share: the text is shared
// without a Thumbnail, and the reason is reported.
void PreviewFailures() {
  share::Payload payload;
  payload.title = L"Preview missing";
  payload.has_text = true;
  payload.text = L"text without its preview";
  payload.preview = L"C:\\gesher-share-check-does-not-exist\\preview.png";
  std::shared_ptr<const share::Content> content;
  HRESULT preview_error = S_OK;
  HRESULT hr = share::Resolve(payload, &content, &preview_error);
  Check(SUCCEEDED(hr) && content && FAILED(preview_error),
        "A preview that does not resolve leaves the text share and reports why");
  if (FAILED(hr) || !content) return;
  auto sink = std::make_shared<RecordingSink>();
  winrt::IInspectable* package = nullptr;
  abi::IDataPackageView* view = Filled(content, sink, &package);
  Check(view != nullptr, "The text is shared without the preview");
  if (view != nullptr) {
    Formats formats;
    Check(StandardFormats(&formats) && Contains(view, formats.text) &&
              !Contains(view, formats.storage_items) && !Contains(view, formats.bitmap),
          "The package without a preview has only its text");
    abi::IRandomAccessStreamReference* thumbnail = Thumbnail(view);
    Check(thumbnail == nullptr, "No Thumbnail is invented for a missing preview");
    winrt::Release(thumbnail);
  }
  winrt::Release(view);
  winrt::Release(package);
  Check(Reported(*sink, {share::kRequested, share::kReleased}, 5000),
        "A share without its preview ends like any other");
}

// The session pumps its window until ShareEnd says the share is over, or
// until its Deadline() passes.
void ShareEnds() {
  const ULONGLONG t = 1000;  // any GetTickCount64 value
  const ULONGLONG grace = share::kCanceledGraceMs;
  const unsigned a = 1, b = 2;  // package ids

  share::ShareEnd canceled;
  Check(canceled.Deadline() == share::ShareEnd::kNoDeadline, "A new share has no deadline of its own");
  Check(!canceled.On(share::kRequested, a, t), "A request does not end the share");
  Check(!canceled.On(share::kCanceled, a, t), "ShareCanceled does not end the share at once");
  Check(canceled.Deadline() == t + grace, "ShareCanceled starts the grace period");
  Check(!canceled.Ended(t + grace - 1), "The share stays open during the grace period");
  Check(canceled.Ended(t + grace), "A canceled share ends when its grace period expires");
  Check(!canceled.On(share::kCanceled, a, t + 10) && canceled.Deadline() == t + grace,
        "A repeated ShareCanceled does not extend the grace period");

  share::ShareEnd reopened;
  reopened.On(share::kRequested, a, t);
  reopened.On(share::kCanceled, a, t);
  Check(!reopened.On(share::kRequested, b, t + 5) &&
            reopened.Deadline() == share::ShareEnd::kNoDeadline && !reopened.Ended(t + grace + 1),
        "A new request after ShareCanceled cancels the grace period");
  Check(!reopened.On(share::kReleased, a, t + 6), "The first package's Destroyed leaves the new one open");
  Check(reopened.On(share::kReleased, b, t + 7), "The new package's Destroyed ends the share");

  share::ShareEnd destroyed;
  destroyed.On(share::kRequested, a, t);
  destroyed.On(share::kCanceled, a, t);
  Check(destroyed.On(share::kReleased, a, t + 1), "Destroyed during the grace period ends the share at once");

  share::ShareEnd failed;
  Check(!failed.On(share::kRequestFailed, a, t) && failed.Deadline() == t + grace &&
            failed.Ended(t + grace),
        "A failed request ends the share after the grace period, not the 30-minute limit");

  share::ShareEnd live_failed;
  live_failed.On(share::kRequested, a, t);
  Check(!live_failed.On(share::kRequestFailed, b, t) &&
            live_failed.Deadline() == share::ShareEnd::kNoDeadline && !live_failed.Ended(t + grace),
        "A failed request puts no deadline on a live package");

  share::ShareEnd one_canceled;
  one_canceled.On(share::kRequested, a, t);
  one_canceled.On(share::kRequested, b, t);
  Check(!one_canceled.On(share::kCanceled, a, t + 1) &&
            one_canceled.Deadline() == share::ShareEnd::kNoDeadline && !one_canceled.Ended(t + grace + 1),
        "ShareCanceled of one package does not start the grace period while another is live");
  Check(!one_canceled.On(share::kCanceled, b, t + 2) && one_canceled.Deadline() == t + 2 + grace,
        "The grace period starts once every live package has been dismissed");
  Check(!one_canceled.On(share::kReleased, b, t + 3) && one_canceled.Deadline() == t + 2 + grace &&
            one_canceled.Ended(t + 2 + grace),
        "B's Destroyed keeps the grace period while A is still undestroyed, and it still ends the share");
  Check(one_canceled.On(share::kReleased, a, t + 4), "The last package's Destroyed ends the share at once");

  share::ShareEnd twice;
  twice.On(share::kRequested, a, t);
  twice.On(share::kRequested, b, t);
  Check(!twice.On(share::kReleased, a, t), "An earlier package's Destroyed does not end the share");
  Check(twice.On(share::kReleased, b, t), "The last package's Destroyed ends the share");

  share::ShareEnd preview;
  preview.On(share::kRequested, a, t);
  Check(!preview.On(share::kPreviewFailed, a, t) && preview.Deadline() == share::ShareEnd::kNoDeadline &&
            !preview.Ended(t + grace + 1),
        "A package filled without its preview stays live");
  Check(preview.On(share::kReleased, a, t + 1), "Its Destroyed still ends the share");

  share::ShareEnd completed;
  completed.On(share::kRequested, a, t);
  completed.On(share::kRequested, b, t);
  Check(completed.On(share::kCompleted, a, t), "ShareCompleted ends the share, another live package included");
  Check(completed.On(share::kRequested, b, t) && completed.On(share::kCanceled, b, t),
        "An ended share stays ended");
}

void Failures() {
  share::Payload untitled;
  untitled.has_text = true;
  untitled.text = L"text";
  std::shared_ptr<const share::Content> content;
  Check(share::Resolve(untitled, &content) == E_INVALIDARG && !content,
        "A payload without the mandatory title is refused");

  share::Payload missing;
  missing.title = L"Missing";
  missing.files.push_back(L"C:\\gesher-share-check-does-not-exist\\missing.bin");
  Check(FAILED(share::Resolve(missing, &content)) && !content, "A missing file fails, never shares less");

  share::Payload text;
  text.title = L"Text";
  text.has_text = true;
  text.text = L"t";
  Check(SUCCEEDED(share::Resolve(text, &content)), "A text payload resolves");
  IUnknown* handler = nullptr;
  auto sink = std::make_shared<RecordingSink>();
  share::CreateDataRequestedHandler(content, sink, &handler);
  abi::ITypedEventHandler* typed = nullptr;
  handler->QueryInterface(abi::IID_DataRequestedHandler, reinterpret_cast<void**>(&typed));
  auto* request = new Request(nullptr);
  auto* args = new Args(request);
  Check(FAILED(typed->Invoke(nullptr, args)) && !request->failed_text.empty(),
        "A request without a package reports Windows' share failure text");
  Check(sink->Events() == std::vector<int>{share::kRequestFailed},
        "A failed request is reported, so the session does not wait for the 30-minute limit");
  Check(sink->Packages() == std::vector<unsigned>{1}, "A failed request carries its package id");
  args->Release();
  request->Release();
  typed->Release();
  handler->Release();

  // A session that cannot reach the UI ends with its thread joined.
  share::Session* session = share::Start(missing, GetCurrentProcessId());
  Check(session != nullptr, "A session starts");
  HRESULT error = S_OK;
  int state = share::Await(session, share::kPreparing, 60000, &error);
  Check(state == share::kFailed && FAILED(error), "An unresolvable session fails before showing");
  share::Release(session);

  session = share::Start(text, GetCurrentProcessId());
  share::Cancel(session);
  state = share::Await(session, share::kPreparing, 60000, &error);
  Check(state == share::kFailed || state == share::kEnded, "A canceled session ends");
  share::Release(session);
}

}  // namespace

int main() {
  HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  if (FAILED(hr)) {
    printf("FAIL: CoInitializeEx 0x%08lx\n", static_cast<unsigned long>(hr));
    return 1;
  }
  FilledPackage();
  PreviewPackage();
  PreviewFailures();
  ShareEnds();
  Failures();
  printf("Share UI available on this host (informational): %s\n",
         share::Available() ? "yes" : "no");
  CoUninitialize();
  printf("share_windows_test: %d checks, %d failed\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
