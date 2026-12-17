// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0

// Gesher (devices track): Windows' Share UI for an Android ACTION_SEND chooser
// (docs/windows-share.md). The system server's chooser offers it as a system
// share target. The content is the application's own payload: text, HTML, a
// title and copies of content:// streams the sender could delegate. A text
// share's preview image is the package's Thumbnail, which the target may read,
// never a file.
//
// Windows.ApplicationModel.DataTransfer is reached through its ABI
// (share_abi.h).
#pragma once

#include <windows.h>
#include <objbase.h>  // IUnknown, which WIN32_LEAN_AND_MEAN leaves out

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace gesher::devices::share {

struct Payload {
  std::wstring title;  // DataPackagePropertySet.Title, which Windows requires
  bool has_text = false;
  std::wstring text;   // DataPackage.SetText
  bool has_html = false;
  std::wstring html;   // an HTML fragment for HtmlFormatHelper.CreateHtmlFormat
  std::vector<std::wstring> files;  // absolute Win32 paths, shared read-only
  // Absolute Win32 path of a text share's preview image, or empty. It is only
  // DataPackagePropertySet.Thumbnail, never a storage item or bitmap: the
  // target gets the text plus this thumbnail, which it may read
  // (ShareOperation.Data.Properties.Thumbnail). Its file has the lifetime of
  // `files` (Session).
  std::wstring preview;
};

// The payload with its files resolved as StorageFiles. Immutable once made.
struct Content;

// Resolves the payload's files (StorageFile.GetFileFromPathAsync, bounded) and
// its preview (RandomAccessStreamReference.CreateFromFile). A preview that does
// not resolve does not fail the content: it has no preview, and *preview_error
// (if given) is why; otherwise S_OK.
HRESULT Resolve(const Payload& payload, std::shared_ptr<const Content>* content,
                HRESULT* preview_error = nullptr);

// Fills a DataPackage (any interface of Windows.ApplicationModel.DataTransfer.
// DataPackage) with the content. The preview is set as the package's
// Thumbnail property; if that fails the package is filled without it, and
// *preview_error (if given) is why; otherwise S_OK.
HRESULT Fill(const std::shared_ptr<const Content>& content, IUnknown* data_package,
             HRESULT* preview_error = nullptr);

// Receives the shared DataPackages' ShareCompleted, ShareCanceled and
// Destroyed events, from any thread; kRequested from the DataRequested
// handler once it filled a package and watches its Destroyed, and
// kRequestFailed when it could not (Windows then shows its failure text);
// kPreviewFailed (before kRequested) when it filled the package without the
// preview, which does not change the share's end.
// `package` is the id the DataRequested handler gave the request's package
// (from 1, unique for the handler); its events carry the same id.
enum Event : int {
  kCompleted = 1,
  kCanceled = 2,
  kReleased = 3,
  kRequested = 4,
  kRequestFailed = 5,
  kPreviewFailed = 6,
};
struct Sink {
  virtual ~Sink() = default;
  virtual void On(int event, unsigned package) = 0;
};

// How long a dismissed share (ShareCanceled, or a request that failed) keeps
// its session when Windows does not destroy the packages sooner.
constexpr DWORD kCanceledGraceMs = 30 * 1000;
// The session's longest life after showing, whatever Windows reports.
constexpr DWORD kMaxShareMs = 30 * 60 * 1000;

// Whether a shown share is over, from its sink's events in the order reported,
// each with its package id and the GetTickCount64 time it was handled. Windows
// may request more than one DataPackage for one Share UI, and ShareCanceled
// does not say that Windows has let go of the package. Each requested package
// is live, dismissed (ShareCanceled) or destroyed. The share ends:
// - on ShareCompleted;
// - once every package Windows requested has been destroyed;
// - kCanceledGraceMs after a dismissal, unless one of the above ends it
//   sooner. The grace period runs only while no requested package is live:
//   it starts once every live package has been dismissed, or on a failed
//   request when no package is live, and a new request cancels it.
// Session also ends it on kStop and kMaxShareMs after showing.
class ShareEnd {
 public:
  static constexpr ULONGLONG kNoDeadline = ~0ULL;

  // Records `event` for `package` at `now`; true once the share has ended.
  bool On(int event, unsigned package, ULONGLONG now) {
    if (ended_) return true;
    if (event == kPreviewFailed) return Ended(now);  // the package is still filled
    if (event == kRequested) {
      packages_[package] = kLive;
    } else if (event == kCompleted) {
      // Ends the whole share, any other requested package included, as it
      // did before packages were told apart: a target has taken the content.
      ended_ = true;
    } else if (event == kCanceled) {
      dismissed_ = true;
      auto found = packages_.find(package);
      if (found != packages_.end() && found->second == kLive) found->second = kDismissed;
    } else if (event == kReleased) {
      auto found = packages_.find(package);
      if (found != packages_.end()) found->second = kDestroyed;
      // With no package left undestroyed this ends at once. That is safe only
      // because the handler posts kRequested while it still holds the package,
      // so no package's Destroyed is handled before its kRequested.
      if (Open(kLive) == 0 && Open(kDismissed) == 0) ended_ = true;
    } else if (event == kRequestFailed) {
      dismissed_ = true;
    }
    if (!ended_) {
      if (Open(kLive) > 0) {
        grace_end_ = kNoDeadline;
      } else if (dismissed_ && grace_end_ == kNoDeadline) {
        // A repeated dismissal does not extend a running grace period.
        grace_end_ = now + kCanceledGraceMs;
      }
    }
    return Ended(now);
  }

  // The time at which the share ends unless an event ends it sooner, or
  // kNoDeadline; the session waits for events no later than this.
  ULONGLONG Deadline() const { return ended_ ? 0 : grace_end_; }

  // Whether the share has ended by `now`.
  bool Ended(ULONGLONG now) const { return ended_ || now >= grace_end_; }

 private:
  enum PackageState { kLive, kDismissed, kDestroyed };
  int Open(PackageState state) const {
    int count = 0;
    for (const auto& package : packages_) count += package.second == state ? 1 : 0;
    return count;
  }

  std::map<unsigned, PackageState> packages_;  // by id, once requested
  bool dismissed_ = false;  // a ShareCanceled or a failed request was seen
  ULONGLONG grace_end_ = kNoDeadline;
  bool ended_ = false;
};

// The TypedEventHandler<DataTransferManager, DataRequestedEventArgs> Gesher
// registers: it fills the request's DataPackage with `content` and reports
// that package's events to `sink` (may be null).
HRESULT CreateDataRequestedHandler(std::shared_ptr<const Content> content,
                                   std::shared_ptr<Sink> sink, IUnknown** handler);

// Whether this Windows can show the Share UI for a desktop window
// (DataTransferManager.IsSupported, and a visible window station).
bool Available();

// One Share UI. The state moves from kPreparing to kShowing or kFailed, and
// from kShowing to kEnded when the share is over (ShareEnd: completed, every
// requested package destroyed, or kCanceledGraceMs after a dismissal left no
// package live), on Cancel, or kMaxShareMs after showing. Until then the session keeps pumping
// its window's messages and keeps the anchor, the handler registration and
// the StorageFiles (the preview's stream reference included); only then may
// the shared files and the preview file be removed.
enum State : int { kPreparing = 0, kShowing = 1, kEnded = 2, kFailed = 3 };

struct Session;
// Starts the UI on its own STA thread, from a window anchored to the visible
// top-level window of `owner_pid` (none: the primary monitor's work area).
Session* Start(Payload payload, DWORD owner_pid);
// Waits up to `timeout_ms` for a state other than `seen`; *error is the
// failure of kFailed. *preview_error (if given) is S_OK, or why Windows was
// given no preview (Resolve or Fill); the share itself goes on without it.
int Await(Session* session, int seen, DWORD timeout_ms, HRESULT* error,
          HRESULT* preview_error = nullptr);
// Ends a session that has not shown yet, or stops waiting for Windows to
// release a shown package (the Share UI itself belongs to Windows).
void Cancel(Session* session);
// Joins the session thread and frees the session (call Cancel first unless
// the state is kEnded or kFailed).
void Release(Session* session);

}  // namespace gesher::devices::share
