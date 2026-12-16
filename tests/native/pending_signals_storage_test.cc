// SPDX-License-Identifier: Apache-2.0
// Isolated allocation/ownership test of the exact shared queue implementation.
// This is not evidence of Windows delivery, permissions, or per-UID accounting.
#include "gesher/pending_signals.h"
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

static size_t charged;
static size_t limit = 512;
static bool fail_allocation;
extern "C" bool gesher_signal_queue_acquire(bool enforce) {
  if (enforce && charged >= limit) return false;
  ++charged;
  return true;
}
extern "C" void gesher_signal_queue_release() { assert(charged != 0); --charged; }
extern "C" void* __real_malloc(size_t);
extern "C" void __real_free(void*);
extern "C" void* __wrap_malloc(size_t bytes) { return fail_allocation ? nullptr : __real_malloc(bytes); }
extern "C" void __wrap_free(void* ptr) { __real_free(ptr); }
struct Info { int value; char remaining[124]; };
int main() {
  using Queue = gesher::signals::Pending<Info>;
  Info input{}, output{};
  {
    Queue process, thread;
    input.value = 10;
    assert(process.Push(35, -1, input));
    input.value = 20;
    assert(process.Push(35, -1, input));
    assert(thread.Push(35, -1, input));
    assert(charged == 3);
    assert(process.Pop(35, &output) && output.value == 10);
    assert(thread.Pop(35, &output) && output.value == 20);
    assert(process.Pop(35, &output) && output.value == 20);
    assert(charged == 0);
    limit = 0;
    assert(!process.Push(35, -1, input));
    assert(process.Push(35, 0, input));
    assert(!process.Pop(35, &output) && output.value == 0);
    assert(charged == 0);
    limit = 512;
    fail_allocation = true;
    assert(!process.Push(35, -1, input));
    assert(process.Push(35, 0, input));
    assert(!process.Pop(35, &output));
    assert(process.Push(10, -1, input));
    assert(!process.Pop(10, &output));
    fail_allocation = false;
    input.value = 41;
    assert(process.Push(10, -1, input));
    input.value = 99;
    assert(process.Push(10, -1, input));
    assert(charged == 1);
    assert(process.Pop(10, &output) && output.value == 41);
    for (int i = 0; i < 512; ++i) assert(thread.Push(35, -1, input));
    assert(charged == 512);
    thread.Discard(35);
    assert(charged == 0 && thread.Mask() == 0);
    for (int i = 0; i < 40; ++i) assert(thread.Push(35, -1, input));
  }
  assert(charged == 0);  // Queue ownership releases pending records on retirement.
  {
    // POSIX timer records: an exact Push keeps one record per timer even on a
    // standard signal, Find/RemoveIf address only the matching identity, and
    // an ordinary kill (or ITIMER_REAL) coalesces into the pending signal.
    Queue queue;
    auto timer = [](int id) { return [id](const Info& info) { return info.value == id; }; };
    input.value = 1;
    assert(queue.Push(14, -2, input, true));
    input.value = 2;
    assert(queue.Push(14, -2, input, true));
    input.value = 3;
    assert(queue.Push(14, 128, input) && queue.Push(14, 0, input));
    assert(charged == 2 && queue.Peek(14)->value == 1 && queue.Find(14, timer(3)) == nullptr);
    assert(queue.Find(14, timer(2)) != nullptr && queue.Find(14, timer(2))->value == 2);
    queue.Find(14, timer(2))->remaining[0] = 7;  // An overrun is updated in place.
    queue.RemoveIf(14, timer(1));                // Head.
    assert(charged == 1 && queue.Mask() == (uint64_t{1} << 13) && queue.Peek(14)->value == 2 &&
           queue.Peek(14)->remaining[0] == 7);
    input.value = 4;
    assert(queue.Push(14, -2, input, true));
    queue.RemoveIf(14, timer(4));                // Tail: a later record still appends.
    input.value = 5;
    assert(queue.Push(14, -2, input, true) && charged == 2);
    assert(queue.Pop(14, &output) && output.value == 2);
    assert(queue.Pop(14, &output) && output.value == 5);
    assert(queue.Mask() == 0 && queue.Peek(14) == nullptr && charged == 0);
    queue.RemoveIf(14, timer(5));                // Nothing pending stays nothing.
    assert(queue.Mask() == 0);
    for (int value : {801, 6, 802}) {
      input.value = value;
      assert(queue.Push(35, value == 6 ? -2 : -1, input, value == 6));
    }
    queue.RemoveIf(35, timer(6));                // Middle of an RT FIFO.
    input.value = 803;
    assert(queue.Push(35, -1, input) && charged == 3);
    for (int value : {801, 802, 803}) assert(queue.Pop(35, &output) && output.value == value);
    assert(queue.Mask() == 0 && charged == 0);
    input.value = 9;
    assert(queue.Push(35, -1, input));
    queue.RemoveIf(35, timer(10));               // No match keeps the record and its bit.
    assert(queue.Mask() == (uint64_t{1} << 34) && charged == 1);
    queue.RemoveIf(35, timer(9));                // The only record: the signal is no longer pending.
    assert(queue.Mask() == 0 && queue.Peek(35) == nullptr && charged == 0);
    input.value = 11;
    assert(queue.Push(35, -1, input) && queue.Pop(35, &output) && output.value == 11);
    // An exact record that cannot be stored reports failure and never leaves a
    // bare pending bit that would be delivered as a fabricated SI_USER signal.
    limit = 0;
    assert(!queue.Push(14, -2, input, true) && !queue.Push(40, -2, input, true));
    limit = 512;
    fail_allocation = true;
    assert(!queue.Push(14, -2, input, true));
    fail_allocation = false;
    assert(queue.Mask() == 0 && charged == 0);
  }
  auto started = std::chrono::steady_clock::now();
  for (int iteration = 0; iteration < 128; ++iteration) {
    Queue queue;
    for (int i = 0; i < 512; ++i) assert(queue.Push(35, -1, input));
    for (int i = 0; i < 512; ++i) assert(queue.Pop(35, &output));
  }
  auto micros = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - started).count();
  assert(charged == 0);
  std::printf("PASS isolated shared queue: allocation/quota failure, kill fallback, FIFO, "
              "coalescing, timer records (exact, Find, RemoveIf), flush, destruction; queue bytes=%zu; 65536 enqueue/dequeue pairs=%lld us\n",
              sizeof(Queue), static_cast<long long>(micros));
}
