// gesher-base: readiness progress of pipes, FIFOs and sockets for edge-
// triggered and exclusive epoll registrations (epoll.cc).
//
// Linux reports an EPOLLET registration when its file is woken: a write into
// a pipe, a segment or datagram arriving on a socket, a connection queued on
// a listener, room freed for a writer that found none. Windows has no such
// notification for a pipe or socket that is already readable, so epoll.cc
// compares these counters between two looks instead: the bytes this process
// consumed plus the bytes still queued only grow when something arrives,
// and the short writes only change when a writer found no room.
#include <errno.h>
#include <fcntl.h>
#include <windows.h>

#include <gesher/file_description.h>

#include "epoll_progress.h"
#include "event_internal.h"
#include "internal.h"
#include "ofd_internal.h"
#include "pipe_io.h"
#include "record_lock_descriptors.h"
#include "socket_internal.h"

namespace gesher {
namespace {

// A read between the two loads of `consumed` would count its bytes twice or
// not at all. Retry a few times; a description read continuously is
// reported as new, which costs a spurious wakeup and never a lost one.
template <typename Queued>
void SampleCounters(const std::atomic<uint64_t>& consumed, const std::atomic<uint64_t>& output,
                    Queued queued, EdgeProgress* progress) {
  for (int attempt = 0; attempt < 3; ++attempt) {
    const uint64_t before = consumed.load(std::memory_order_acquire);
    uint64_t bytes = 0;
    if (!queued(&bytes)) break;
    if (consumed.load(std::memory_order_acquire) != before) continue;
    progress->kind = EdgeProgress::kSampled;
    progress->sampled_us = MonotonicMicros();
    progress->consumed = before;
    progress->queued = bytes;
    progress->output = output.load(std::memory_order_acquire);
    return;
  }
  progress->kind = EdgeProgress::kFailed;
}

}  // namespace

void SampleEdgeProgress(int fd, EdgeProgress* progress) {
  *progress = {};
  const int saved = errno;
  SocketFd socket;
  if (LookupSocket(fd, &socket)) {
    ws::SocketDescription& description = *socket.description;
    // In-process netlink answers count reads only (no queue length).
    int listening = 0, type = -1;
    if (!description.netlink) {
      // A brokered stream's native placeholder has neither its connection
      // state nor its receive queue. Sample the retained relay's cached state.
      if (ws::HasLoopbackRelay(socket.description)) listening = ws::RelayListening(socket.description);
      else if (ws::GetOption(socket.socket, ws::Option::kAcceptConn, &listening) < 0) listening = 0;
      if (ws::GetOption(socket.socket, ws::Option::kType, &type) < 0) type = -1;
    }
    // A listener counts accepted connections; the queue length is unknown.
    // Datagram and record pairs frame their payload, so FIONREAD counts more
    // than a read returns: those report a read as a possible new event.
    progress->exact = !description.netlink && listening == 0 &&
                      type == static_cast<int>(ws::Type::kStream) &&
                      !description.unix_datagram_pair.load() &&
                      !description.unix_seqpacket_pair.load();
    SampleCounters(description.edge_consumed, description.edge_short_writes,
                   [&](uint64_t* bytes) {
                     if (listening != 0 || description.netlink) return true;
                     int available = 0;
                     if (ws::Available(socket.socket, &available, socket.description) != 0) return false;
                     *bytes = available > 0 ? static_cast<uint64_t>(available) : 0;
                     return true;
                   },
                   progress);
    errno = saved;
    return;
  }
  DescriptorSnapshotPtr snapshot;
  {
    record_locks::DescriptorGuard guard;
    const HANDLE handle = HandleFromFd(fd);
    if (handle == INVALID_HANDLE_VALUE || GetFileType(handle) != FILE_TYPE_PIPE) return;
    snapshot = CaptureDescriptor(fd);
  }
  if (!snapshot || !snapshot->description) {
    errno = saved;
    return;
  }
  OpenFileDescription& description = *snapshot->description;
  const bool readable = (description.Flags() & O_ACCMODE) != O_WRONLY;
  progress->exact = true;
  SampleCounters(description.edge_consumed, description.edge_short_writes,
                 [&](uint64_t* bytes) {
                   if (!readable) return true;
                   int available = 0;
                   if (PipeBytesAvailable(snapshot, &available) < 0) return false;
                   *bytes = available > 0 ? static_cast<uint64_t>(available) : 0;
                   return true;
                 },
                 progress);
  errno = saved;
}

}  // namespace gesher
