// Aligned shared words use native lock-free instructions on Gesher's LLVM
// x86-64/ARM64 targets. No process-local mutex or C++ object enters the section.
#pragma once

#include <stdint.h>

namespace gesher::socket_shared {
static_assert(__atomic_always_lock_free(sizeof(uint64_t), nullptr), "shared socket words must be lock-free");

inline uint64_t Read(const volatile uint64_t* word) {
  return __atomic_load_n(word, __ATOMIC_SEQ_CST);
}
inline void Write(volatile uint64_t* word, uint64_t value) {
  __atomic_store_n(word, value, __ATOMIC_SEQ_CST);
}
inline uint64_t Add(volatile uint64_t* word, uint64_t value) {
  return __atomic_add_fetch(word, value, __ATOMIC_SEQ_CST);
}
inline bool CompareExchange(volatile uint64_t* word, uint64_t* expected, uint64_t desired) {
  return __atomic_compare_exchange_n(word, expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
inline void ChangeBits(volatile uint64_t* word, uint64_t clear, uint64_t set) {
  uint64_t value = Read(word);
  while (!CompareExchange(word, &value, (value & ~clear) | set)) {}
}
}  // namespace gesher::socket_shared
