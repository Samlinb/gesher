// gesher-base: Open File Description (OFD) semantics and status flags tracking.
#pragma once

#include <fcntl.h>
#include <gesher/file_description.h>
#include <gesher/ofd_shared.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <windows.h>

namespace gesher {

struct RevocableFileGroup;
namespace usb_block { struct Description; }
struct FifoEndpoint;
struct OpenFileDescription {
  using Shared = OfdShared;
  std::atomic<DescriptorKind> kind{DescriptorKind::kFile};
  std::atomic<int> local_flags{0};
  // Native handles discovered through the CRT are initialized only after the
  // caller has pinned them and released the descriptor/table transaction.
  std::atomic<bool> initialized{false};
  // File kind is immutable after publication. Cache the one-time seals
  // lookup so ordinary snapshot writes do not query an EA on every call.
  std::atomic<bool> memfd_known{false};
  std::atomic<bool> memfd{false};
  std::atomic<Shared*> shared{nullptr};
  HANDLE mapping = nullptr;
  HANDLE pipe_mutex = nullptr;
  // F_GETPIPE_SZ (pipe_io.cc): the pipe's allocation as the kernel reported
  // it, 0 until first read. It never changes; later queries need no admission.
  std::atomic<int> pipe_capacity{0};
  // Edge-triggered and exclusive epoll registrations (epoll_progress.cc):
  // bytes this process read through the description, and writes that came
  // up short (EAGAIN or partial). Queued bytes plus consumed bytes only grow
  // when new data arrives, so a partial read is no new event.
  std::atomic<uint64_t> edge_consumed{0};
  std::atomic<uint64_t> edge_short_writes{0};
  std::mutex mutex;
  std::shared_ptr<RevocableFileGroup> revocation;
  std::shared_ptr<usb_block::Description> usb_block;
  // Immutable after publication. A USB virtual directory is a local capability,
  // marked kUnshareable so its readonly metadata file cannot escape as a directory.
  std::wstring virtual_directory;
  // A FIFO description's process-local view of its ring (fifo.cc), created
  // on first use and destroyed after the shared section above is released.
  std::shared_ptr<FifoEndpoint> fifo;
  // getdents64's position in a directory (dirent.cc), made on first use;
  // it goes with the description when the last fd on it closes.
  std::shared_ptr<void> directory_stream;
  // Whether the file is one procfs.cc made for a /proc name (its extended
  // attribute, read once): -1 not read yet, 0 no, 1 yes. A file's kind is
  // immutable, so fstat of a memfd reads no attribute after the first.
  std::atomic<signed char> procfs_file{-1};
  // Immutable once the new descriptor is published. Aliases share it via this OFD.
  std::wstring drop_path;
  ~OpenFileDescription();
  int Flags() const;
  void SetFlags(int flags);
  HANDLE Share();  // caller holds mutex; borrowed handle, nullptr on error
  bool Adopt(HANDLE inherited,HANDLE gate=nullptr);  // takes ownership only on success
  bool OwnedPipe() const;
  bool KnownPipeStatus() const;
  void ExposePipe(bool exposed);
  void PipeTransition(bool changing);
};

// Flags retained by Linux F_GETFL, excluding creation-only options.
inline constexpr int kFileStatusFlagsMask =
    O_APPEND | O_NONBLOCK | O_SYNC | O_DSYNC | O_DIRECT | O_NOATIME | O_ASYNC | O_LARGEFILE;
inline constexpr int kOpenDescriptionFlagsMask =
    O_ACCMODE | O_PATH | O_DIRECTORY | O_NOFOLLOW | kFileStatusFlagsMask;
inline constexpr int kModifiableStatusFlags =
    O_APPEND | O_NONBLOCK | O_DIRECT | O_NOATIME | O_ASYNC;

// Registers an OFD for fd with the given initial flags.
int RegisterOfd(int fd, int flags);

// Duplicates the OFD from old_fd to new_fd (shared ownership).
int DupOfd(int old_fd, int new_fd);

// Drops the OFD mapping for fd (decrements shared ownership).
void ForgetOfd(int fd);

// Looks up the OFD for fd.
bool LookupOfd(int fd, std::shared_ptr<OpenFileDescription>* ofd);

// Gets status flags for fd (creating lazily from handle access if not yet registered).
int GetFileStatusFlags(int fd);

// Sets status flags for fd via F_SETFL (modifying only kModifiableStatusFlags).
int SetFileStatusFlags(int fd, int arg);

// Checks if fd has O_APPEND set on its OFD.
bool IsAppendMode(int fd);

// Checks if fd has O_NONBLOCK set on its OFD.
bool IsNonBlockingMode(int fd);

}  // namespace gesher
