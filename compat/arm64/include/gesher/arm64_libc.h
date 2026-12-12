// The arm64 libc.so image and the program headers of the main program, for
// arm64 guest code (docs/arm64.md "libc.so and the debug map").
//
// On an arm64 device libc.so is arm64 code: a library finds a libc function in
// its symbol table (dlsym, its own PLT, or by walking the dynamic linker's
// r_debug list from AT_PHDR) and may patch the function's first instructions
// (an inline hook: Appdome, ShadowHook, Dobby, frida-gum). Gesher's libc is
// host code, so arm64 code had nothing to find. The image gives each libc
// function an arm64 entry point of its own: a thunk that calls the host
// function the translator binds (or the translator's guest definition), long
// enough for an inline hook, which then takes effect for every arm64 caller
// (relocations and dlsym give the thunk).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gesher::arm64 {

// bionic's path and soname for the arm64 libc.so.
inline constexpr char kLibcPath[] = "/apex/com.android.runtime/lib64/bionic/libc.so";
inline constexpr char kLibcSoname[] = "libc.so";

// The bytes each function's thunk takes: room for an inline hook's
// replacement (at most 5 instructions in the common hookers) and the rest.
constexpr size_t kLibcThunkSize = 32;

// One exported function and how its thunk reaches the implementation.
struct LibcFunction {
  std::string name;
  // Nonzero: the translator trampoline's first word, an `SVC #n`, which the
  // translator dispatches by its number alone (compat/arm64/dll/translator.cc
  // BindHost): the thunk is `SVC #n; RET`, position-independent like the
  // trampoline. Zero: the thunk branches to `target` (LDR X16, BR X16).
  uint32_t svc = 0;
  uint64_t target = 0;
  // >= 0: another name of functions[alias] (an earlier entry), sharing its
  // thunk, as libc's aliases (lockf64 = lockf on LP64) share an address.
  int alias = -1;
};

// The size of the image for `functions`, a multiple of 4 KiB.
size_t LibcImageSize(const std::vector<LibcFunction>& functions);

// Writes the image (ET_DYN linked at 0: one PT_LOAD and a PT_DYNAMIC, DT_SONAME
// libc.so, a SysV hash, the dynamic symbols in the order given) to `out`,
// LibcImageSize(functions) bytes. `text_offset`/`text_size` receive the
// thunks' range, and `entries` each function's thunk offset in the image.
void BuildLibcImage(const std::vector<LibcFunction>& functions, uint8_t* out,
                    size_t* text_offset, size_t* text_size, std::vector<size_t>* entries);

// The program headers of the main program (AT_PHDR), in one 4 KiB page: an
// ELF header, PT_PHDR, a PT_LOAD covering the page and a PT_DYNAMIC whose
// DT_DEBUG holds `r_debug`, as the dynamic linker fills it in on Linux. The
// page's last word is a RET, the debug map's r_brk (`ret_offset`).
constexpr size_t kProgramImageSize = 4096;
constexpr size_t kProgramPhnum = 3;
void BuildProgramImage(uint8_t* out, uint64_t r_debug, size_t* phdr_offset, size_t* ret_offset);

}  // namespace gesher::arm64
