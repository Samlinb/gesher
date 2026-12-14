// gesher-exec: runs an Android x86-64 ELF executable as a Windows process
// (docs/exec.md, docs/decisions/0035-exec-elf-processes.md).
//
//   gesher-exec --elf <program> <argv0> [args...]
//   gesher-exec --sh [-c <command> | <script> [args...]]
//
// --elf loads <program> (a PIE: ET_DYN with PT_INTERP, as the NDK builds
// executables) with Gesher's ELF loader and the bionic shim as the main
// program, the way bionic's linker would: its DT_NEEDED libraries from
// $LD_LIBRARY_PATH (then the program's own directory), init functions called
// with (argc, argv, envp), then its entry point (_start) on a stack laid out as
// Linux's: argc, argv, envp, the auxiliary vector. bionic's __libc_init, exit,
// _exit and getauxval are provided here; stdin/stdout/stderr are the
// inherited handles (binary). The exit status is the program's (low 8 bits),
// 128 + signal when it aborts or faults, 1 when it cannot be linked (bionic's
// "CANNOT LINK EXECUTABLE").
//
// --sh runs gesher_shell.cc (docs/exec.md, ADR 0060).
//
// libcore's process natives (compat/libcore/process.cc) start this for
// ProcessBuilder / Runtime.exec of an ELF file or of sh.

#include <gesher/arm64_runtime.h>
#include <gesher/bionic_shim.h>
#include <gesher/elf_loader.h>
#include <gesher/system_properties.h>
#include <gesher/environment.h>
#include <gesher/storage_policy.h>
#include <gesher/fork.h>
#include <gesher/protected_startup.h>

#include "../../binder/protected_client_startup.h"
#include "../../usb_storage/protected_runtime_client.h"

#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <malloc.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <atomic>
#include <iterator>
#include <string>
#include <vector>

#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>

#include "exec_spawn.h"
#include "gesher_shell.h"
#include "spawn_actions.h"

#if defined(__x86_64__)
#define SYSV __attribute__((sysv_abi))
#elif defined(__aarch64__)
#define SYSV
#endif

namespace elf = gesher::elf;
namespace ex = gesher::exec;

// Enters the program: %rsp = `sp` (argc at 0(%rsp)), %rdx = 0 (no rtld fini
// function), jump to `entry`. Microsoft ABI: rcx/x0 = entry, rdx/x1 = sp.
extern "C" [[noreturn]] void gesher_exec_enter(void* entry, void* sp);
#if defined(__x86_64__)
asm(".text\n"
    ".globl gesher_exec_enter\n"
    ".p2align 4\n"
    "gesher_exec_enter:\n"
    "  movq %rdx, %rsp\n"
    "  xorl %ebp, %ebp\n"
    "  xorl %edx, %edx\n"
    "  jmpq *%rcx\n");
#elif defined(__aarch64__)
asm(".text\n"
    ".globl gesher_exec_enter\n"
    ".p2align 2\n"
    "gesher_exec_enter:\n"
    "  mov x16, x0\n"
    "  mov sp, x1\n"
    "  mov x29, #0\n"
    "  mov x30, #0\n"
    "  mov x0, #0\n"
    "  br x16\n");
#endif

namespace {

// Linux's signal numbers, for exit statuses.
constexpr int kSigill = 4, kSigtrap = 5, kSigabrt = 6, kSigbus = 7, kSigfpe = 8, kSigsegv = 11;
// The CRT's SIGABRT (gesher-base's <signal.h> uses Linux's numbers).
constexpr int kCrtSigabrt = 22;

const char* g_name = "gesher-exec";  // for messages: the program's argv[0]
int g_link_failure_status = 1;

[[noreturn]] void Die(int status, const char* fmt, const char* a = "", const char* b = "") {
  fprintf(stderr, fmt, a, b);
  fflush(stderr);
  ExitProcess(static_cast<UINT>(status));
}

// --- the program's view of its process -------------------------------------

struct ProgramState {
  std::wstring path;                 // the ELF file
  std::vector<std::string> args;     // argv
  std::vector<std::string> env;      // "NAME=value"
  std::vector<char*> argv, envp;     // NULL-terminated
  std::vector<uint64_t> auxv;        // pairs, AT_NULL-terminated
  alignas(16) uint8_t random[16] = {};
};
ProgramState* g_program = nullptr;

// bionic's data the program may import: environ and __progname.
const char* g_progname = "";

std::atomic<bool> g_exiting{false};

using FinalizeFn = void (SYSV*)(void*);
using AtexitFn = int (SYSV*)(void (SYSV*)(void*), void*, void*);
using GetauxvalFn = uint64_t (SYSV*)(uint64_t);
GetauxvalFn g_shim_getauxval = nullptr;

// exit(): __cxa_atexit/atexit handlers (static destructors, the executable's
// .fini_array) in reverse order, stdio flushed, then the low 8 bits as the
// process's exit code, as on Linux.
[[noreturn]] void SYSV Exit(int status) {
  if (!g_exiting.exchange(true)) {
    if (auto finalize = reinterpret_cast<FinalizeFn>(gesher::bionic::LookupBionicSymbol("__cxa_finalize"))) {
      finalize(nullptr);
    }
  }
  fflush(nullptr);
  // A forked child runs no DLL detach routines (ADR 0092): they may close
  // handles the clone did not inherit.
  if (gesher::InForkedChild()) TerminateProcess(GetCurrentProcess(), static_cast<UINT>(status) & 0xff);
  ExitProcess(static_cast<UINT>(status) & 0xff);
}

// _exit()/_Exit(): no handlers and no stdio flush, as on Linux.
[[noreturn]] void SYSV UnderscoreExit(int status) {
  if (gesher::InForkedChild()) TerminateProcess(GetCurrentProcess(), static_cast<UINT>(status) & 0xff);
  ExitProcess(static_cast<UINT>(status) & 0xff);
}

uint64_t SYSV Getauxval(uint64_t type) {
  if (g_program != nullptr && type != 0) {
    for (size_t i = 0; i + 1 < g_program->auxv.size(); i += 2) {
      if (g_program->auxv[i] == type) return g_program->auxv[i + 1];
    }
  }
  return g_shim_getauxval != nullptr ? g_shim_getauxval(type) : 0;
}

// bionic's __libc_fini: the executable's .fini_array between crtbegin's -1
// and crtend's NULL, run in reverse.
void SYSV LibcFini(void* array) {
  using Dtor = void (SYSV*)();
  auto* fini = static_cast<Dtor*>(array);
  const Dtor minus1 = reinterpret_cast<Dtor>(static_cast<uintptr_t>(-1));
  if (fini == nullptr || fini[0] != minus1) return;
  ++fini;
  size_t count = 0;
  while (fini[count] != nullptr) ++count;
  while (count > 0) {
    Dtor d = fini[--count];
    if (d != minus1) d();
  }
}

// bionic's structors_array_t (libc_init_common.h): the dynamic __libc_init
// uses fini_array only.
struct Structors {
  void* preinit_array;
  void* init_array;
  void* fini_array;
};
using MainFn = int (SYSV*)(int, char**, char**);

// __libc_init(raw_args, onexit, main, structors): what the NDK's _start calls
// (crtbegin.c's _start_main). The dynamic linker already ran the init arrays.
[[noreturn]] void SYSV LibcInit(void* raw_args, void (SYSV*)(void), MainFn slingshot,
                                const Structors* structors) {
  auto* words = static_cast<uintptr_t*>(raw_args);
  int argc = static_cast<int>(words[0]);
  char** argv = reinterpret_cast<char**>(words + 1);
  char** envp = argv + argc + 1;
  if (structors != nullptr && structors->fini_array != nullptr) {
    if (auto atexit_fn = reinterpret_cast<AtexitFn>(gesher::bionic::LookupBionicSymbol("__cxa_atexit"))) {
      atexit_fn(LibcFini, structors->fini_array, nullptr);
    }
  }
  Exit(slingshot(argc, argv, envp));
}

// A fault or exception nothing handled: gesher-base's crash report first (the
// filter installed before this one), then 128 + the signal Linux would send.
LPTOP_LEVEL_EXCEPTION_FILTER g_previous_filter = nullptr;

LONG WINAPI OnUnhandled(EXCEPTION_POINTERS* info) {
  if (g_previous_filter != nullptr) g_previous_filter(info);
  int status = ex::ExitStatus(info->ExceptionRecord->ExceptionCode);
  if (status < 128 || status > 128 + 64) status = 128 + kSigsegv;
  const char* what = status == 128 + kSigsegv ? "SIGSEGV"
                     : status == 128 + kSigill ? "SIGILL"
                     : status == 128 + kSigfpe ? "SIGFPE"
                     : status == 128 + kSigtrap ? "SIGTRAP"
                     : status == 128 + kSigbus ? "SIGBUS"
                                               : "SIGABRT";
  fprintf(stderr, "%s: terminated by %s (exception 0x%08lx)\n", g_name, what,
          info->ExceptionRecord->ExceptionCode);
  // A forked child dies as Linux kills it: no stdio flush, and an exit code
  // its parent reads as the signal (gesher/fork.h).
  if (gesher::InForkedChild()) TerminateProcess(GetCurrentProcess(), gesher::ForkSignalExitCode(status - 128));
  fflush(stdout);
  fflush(stderr);
  ExitProcess(gesher::SignalExitCode(status - 128));
}

// The same as a vectored handler, last in line: faults in the program's code
// (no Windows unwind data) are taken here before Windows walks its stack. The
// loader's and gesher-base's handlers (unresolved imports, %fs sites, stack
// growth) come first.
LONG CALLBACK OnFatal(EXCEPTION_POINTERS* info) {
  switch (info->ExceptionRecord->ExceptionCode) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_IN_PAGE_ERROR:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_INT_OVERFLOW:
    case EXCEPTION_STACK_OVERFLOW:
    case EXCEPTION_DATATYPE_MISALIGNMENT:
      return OnUnhandled(info);
    default:
      return EXCEPTION_CONTINUE_SEARCH;
  }
}

// abort() (the shim's runs the program's SIGABRT handler first, then the
// CRT's abort, which raises the CRT's SIGABRT): 128 + SIGABRT.
void OnCrtAbort(int) {
  if (gesher::InForkedChild()) TerminateProcess(GetCurrentProcess(), gesher::ForkSignalExitCode(kSigabrt));
  fflush(stdout);
  fflush(stderr);
  ExitProcess(gesher::SignalExitCode(kSigabrt));
}

// LD_LIBRARY_PATH's directories (':' or ';' separated; "C:/x" kept whole).
std::vector<std::string> LibraryPath(const std::string& value) {
  std::vector<std::string> out;
  char sep = value.find(';') != std::string::npos ? ';' : ':';
  size_t start = 0;
  while (start < value.size()) {
    size_t end = value.find(sep, start);
    if (end == std::string::npos) end = value.size();
    if (sep == ':' && end - start == 1 && end + 1 < value.size() && (value[end + 1] == '/' || value[end + 1] == '\\')) {
      end = value.find(sep, end + 1);
      if (end == std::string::npos) end = value.size();
    }
    if (end > start) out.push_back(value.substr(start, end - start));
    start = end + 1;
  }
  return out;
}

DWORD WINAPI ProgramThread(void*) {
  ProgramState& p = *g_program;
  if (!elf::SetupThreadTls()) Die(1, "%s: no TLS slot for the program's thread\n", g_name);

  gesher::bionic::InstallBionicShim();
  // The program is the whole process, so the shim owns every signal: a signal
  // another process sends reaches the program's handlers, and SIG_DFL acts as
  // Linux's default (docs/exec.md).
  gesher::bionic::InstallSignalHook(true);
  g_shim_getauxval = reinterpret_cast<GetauxvalFn>(gesher::bionic::LookupBionicSymbol("getauxval"));
  gesher::bionic::AddBionicSymbol("__libc_init", reinterpret_cast<void*>(&LibcInit));
  gesher::bionic::AddBionicSymbol("exit", reinterpret_cast<void*>(&Exit));
  gesher::bionic::AddBionicSymbol("_exit", reinterpret_cast<void*>(&UnderscoreExit));
  gesher::bionic::AddBionicSymbol("_Exit", reinterpret_cast<void*>(&UnderscoreExit));
  gesher::bionic::AddBionicSymbol("getauxval", reinterpret_cast<void*>(&Getauxval));
  gesher::bionic::AddBionicSymbol("__progname", &g_progname);

  int argc = static_cast<int>(p.args.size());
  elf::SetInitArguments(argc, p.argv.data(), p.envp.data());

  elf::LoadOptions options;
  options.main_executable = true;
  for (const std::string& e : p.env) {
    if (e.rfind("LD_LIBRARY_PATH=", 0) == 0) {
      options.environment_search_paths = LibraryPath(e.substr(16));
    }
  }
  std::string program = ex::Narrow(p.path);
  size_t slash = program.find_last_of("\\/");
  if (slash != std::string::npos) options.search_paths.push_back(program.substr(0, slash));

  std::string error;
  elf::Library* lib = elf::Load(program.c_str(), &error, options);
  if (lib == nullptr) Die(g_link_failure_status, "CANNOT LINK EXECUTABLE \"%s\": %s\n", g_name, error.c_str());
  elf::ExecutableInfo info;
  if (!elf::GetExecutableInfo(lib, &info) || info.entry == nullptr) {
    Die(g_link_failure_status, "CANNOT LINK EXECUTABLE \"%s\": %s has no entry point\n", g_name, program.c_str());
  }
  if (!info.has_interp) {
    fprintf(stderr, "%s: warning: %s has no PT_INTERP (a shared library?); entering it anyway\n", g_name,
            program.c_str());
  }

  // The auxiliary vector (getauxval answers from it too).
  BCryptGenRandom(nullptr, p.random, sizeof(p.random), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
  const uint64_t auxv[] = {
      3, reinterpret_cast<uint64_t>(info.phdr),      // AT_PHDR
      4, 56,                                          // AT_PHENT: sizeof(Elf64_Phdr)
      5, info.phnum,                                  // AT_PHNUM
      6, 4096,                                        // AT_PAGESZ
      7, 0,                                           // AT_BASE: no interpreter mapped
      8, 0,                                           // AT_FLAGS
      9, reinterpret_cast<uint64_t>(info.entry),     // AT_ENTRY
      11, 10000, 12, 10000, 13, 10000, 14, 10000,    // AT_UID, AT_EUID, AT_GID, AT_EGID
      16, 0,                                          // AT_HWCAP
      17, 100,                                        // AT_CLKTCK
      23, 0,                                          // AT_SECURE
      25, reinterpret_cast<uint64_t>(p.random),      // AT_RANDOM
      26, 0,                                          // AT_HWCAP2
      31, reinterpret_cast<uint64_t>(p.argv[0]),     // AT_EXECFN
      0, 0};                                          // AT_NULL
  p.auxv.assign(std::begin(auxv), std::end(auxv));
  // getuid() and the like answer for the shim; ask it for consistency.
  if (g_shim_getauxval != nullptr) {
    for (size_t i = 0; i + 1 < p.auxv.size(); i += 2) {
      if (p.auxv[i] >= 11 && p.auxv[i] <= 14) p.auxv[i + 1] = g_shim_getauxval(p.auxv[i]);
    }
  }

  // The initial stack: argc, argv[], NULL, envp[], NULL, auxv pairs.
  size_t words = 1 + p.argv.size() + p.envp.size() + p.auxv.size();
  auto* raw = static_cast<uint8_t*>(alloca(words * 8 + 32));
  auto* block = reinterpret_cast<uint64_t*>((reinterpret_cast<uintptr_t>(raw) + 15) & ~uintptr_t{15});
  size_t w = 0;
  block[w++] = static_cast<uint64_t>(argc);
  for (char* a : p.argv) block[w++] = reinterpret_cast<uint64_t>(a);
  for (char* e : p.envp) block[w++] = reinterpret_cast<uint64_t>(e);
  for (uint64_t a : p.auxv) block[w++] = a;
  fflush(nullptr);
  if (info.aarch64) {
    // An arm64-v8a program: its _start runs through the translator with this
    // block as its stack (docs/arm64.md); it ends with exit() like any other.
    gesher::arm64::RunProgram(info.entry, block, words);
    Die(1, "%s: the program's _start returned\n", g_name);
  }
  gesher_exec_enter(info.entry, block);
}

int RunElf(const std::wstring& path, const std::vector<std::string>& args) {
  // This guard is deliberately at the final loader entry, not only in the
  // authority's direct --elf parser. Encoded spawn and future exec transitions
  // cannot carry UID 0 into a package-controlled ELF image.
  if (!ex::CanLoadExecutableElf(path)) {
    std::fprintf(stderr, "gesher-exec: ELF image is not authorized for this protected process\n");
    return 126;
  }
  static ProgramState state;
  g_program = &state;
  state.path = path;
  state.args = args;
  // The environment, as UTF-8 "NAME=value" (Windows' per-drive "=C:" entries
  // are left out).
  if (!gesher::VisitEnvironment([](const char* entry, void* context) {
        static_cast<std::vector<std::string>*>(context)->emplace_back(entry);
      }, &state.env)) return 1;
  for (std::string& a : state.args) state.argv.push_back(a.data());
  state.argv.push_back(nullptr);
  for (std::string& e : state.env) state.envp.push_back(e.data());
  state.envp.push_back(nullptr);
  g_name = state.args.empty() ? "gesher-exec" : state.args[0].c_str();
  const char* base = strrchr(g_name, '/');
  g_progname = base != nullptr ? base + 1 : g_name;

  // Linux's default 8 MiB stack, committed: NDK code does not probe the stack
  // as Windows code does, so it may skip the guard page.
  HANDLE thread = CreateThread(nullptr, 8u << 20, ProgramThread, nullptr, 0, nullptr);
  if (thread == nullptr) Die(1, "%s: cannot create the program's thread\n", g_name);
  WaitForSingleObject(thread, INFINITE);
  // _start never returns; the program ends with exit().
  return 1;
}

int RunArguments(const std::vector<std::string>& args) {
  if (args.size() >= 3 && args[0] == "--elf") {
    return RunElf(ex::Widen(args[1]), std::vector<std::string>(args.begin() + 2, args.end()));
  }
  if (!args.empty() && args[0] == "--sh") {
    return ex::RunShell(std::vector<std::string>(args.begin() + 1, args.end()));
  }
  if (!args.empty() && args[0] == "--su") {
    uint32_t uid = UINT32_MAX, gid = UINT32_MAX;
    if (!gesher::usb_storage::ProtectedRuntimeCredentials(&uid, &gid) || uid != 0 || gid != 0) {
      std::fprintf(stderr, "su: no active authorized root process\n");
      return 1;
    }
    // This is the real shell in an authority-admitted UID 0 process. Every
    // media operation still goes through that process's revocable grant;
    // UID 0 itself never grants access to a disk or another Windows object.
    std::vector<std::string> shell(args.begin() + 1, args.end());
    if (!shell.empty() && (shell.front() == "0" || shell.front() == "root")) {
      shell.erase(shell.begin());
    }
    if (!shell.empty() && shell.front() != "-c") {
      std::fprintf(stderr, "su: supported syntax is su [root|0] [-c COMMAND]\n");
      return 2;
    }
    if (!shell.empty() && shell.size() != 2) {
      std::fprintf(stderr, "su: -c requires one command\n");
      return 2;
    }
    return ex::RunShell(shell);
  }
  if (args.size() >= 2 && args[0] == "--tool") {
    return ex::RunTool(args[1], std::vector<std::string>(args.begin() + 2, args.end()));
  }
  if (!args.empty() && args[0] == "--spawn") {
    ex::SpawnRequest request;
    if (!ex::DecodeSpawn(std::vector<std::string>(args.begin() + 1, args.end()), &request)) {
      fprintf(stderr, "gesher-exec: invalid spawn setup\n");
      return 127;
    }
    if (ex::ApplySpawnActions(request) != 0) return 127;
    ex::Launch launch;
    int prepared_error = ex::PrepareLaunchProgramInPath(request.program, request.argv, "", request.search,
                                                       request.search_path, &launch);
    if (prepared_error != 0) {
      errno = prepared_error;
      return ex::SpawnFailure("program lookup", request.program.c_str());
    }
    if (!gesher::usb_storage::ProtectedRuntimeEnabled() &&
        (launch.kind == "elf" || launch.kind == "sh" || launch.kind == "tool" ||
         (launch.kind == "script" && launch.application == ex::LauncherPath()))) {
      int count = 0;
      wchar_t** prepared = CommandLineToArgvW(launch.command_line.c_str(), &count);
      if (prepared == nullptr) return ex::SpawnFailure("prepared arguments", request.program.c_str());
      std::vector<std::string> next;
      for (int i = 1; i < count; ++i) next.push_back(ex::Narrow(prepared[i]));
      LocalFree(prepared);
      g_link_failure_status = 127;
      return RunArguments(next);
    }
    // A protected encoded spawn must expose its resolved target to the
    // authority and receive a fresh exact-process grant. It never executes an
    // arbitrary resolved image inline with the wrapper's credentials.
    // Ordinary PE/batch programs keep the wait-and-propagate convention.
    std::vector<ex::ChildFd> fds;
    std::vector<std::pair<int, gesher::DescriptorSnapshotPtr>> captured;
    if (gesher::CaptureDescriptors(&captured, false) != 0) return 127;
    for (auto& [fd, snapshot] : captured) {
      fds.push_back({fd, snapshot->handle, std::move(snapshot)});
    }
    PROCESS_INFORMATION process{};
    if (ex::SpawnWithFds(launch, nullptr, L"", fds, &process) != 0) return 127;
    fds.clear();
    CloseHandle(process.hThread);
    DWORD status = 127;
    if (WaitForSingleObject(process.hProcess, INFINITE) == WAIT_OBJECT_0) {
      GetExitCodeProcess(process.hProcess, &status);
    }
    CloseHandle(process.hProcess);
    return ex::ExitStatus(status);
  }
  fprintf(stderr,
          "usage: gesher-exec --elf <program> <argv0> [args...]\n"
          "       gesher-exec --sh [-c <command> | <script> [args...]]\n"
          "       gesher-exec --tool <name> [args...]\n");
  return 2;
}

}  // namespace

int main() {
  int argc = 0;
  wchar_t** wargv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (!wargv || argc < 1) return 1;
  std::vector<std::string> args;
  bool invalid = false;
  for (int i = 1; i < argc; ++i) {
    std::string value = ex::Narrow(wargv[i]);
    if (ex::Widen(value) != wargv[i]) invalid = true;
    args.push_back(std::move(value));
  }
  LocalFree(wargv);
  if (invalid) return 1;
  bool binder = false, runtime = false;
  while (!args.empty() && (args.front() == gesher::kProtectedBinderStartupOption ||
                           args.front() == "--gesher-protected-runtime")) {
    const bool binder_option = args.front() == gesher::kProtectedBinderStartupOption;
    const size_t native_arguments = binder_option ? 5 : 4;
    if (args.size() <= native_arguments || (binder_option ? binder : runtime)) return 1;
    const bool configured = binder_option
        ? gesher::ConfigureProtectedBinderStartup(args[1], args[2], args[3], args[4])
        : gesher::usb_storage::ConfigureProtectedRuntimeStartup(args[1], args[2], args[3]);
    if (!configured) return 1;
    if (binder_option) binder = true;
    else runtime = true;
    args.erase(args.begin(), args.begin() + native_arguments);
  }
  if (binder != runtime) return 1;
  if (runtime) {
    const DWORD status = gesher::InitializeProtectedProcessResources();
    if (status != ERROR_SUCCESS) return 1;
  }
  gesher::InitializeExternalStoragePolicy();
  // Publish the inherited property session before the shell copies its env.
  gesher::properties::Initialize();
  // Bytes in and out unchanged, as on Linux; no Windows error dialogs.
  _setmode(0, _O_BINARY);
  _setmode(1, _O_BINARY);
  _setmode(2, _O_BINARY);
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
  _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
  signal(kCrtSigabrt, OnCrtAbort);
  g_previous_filter = SetUnhandledExceptionFilter(OnUnhandled);
  AddVectoredExceptionHandler(0, OnFatal);

  return RunArguments(args);
}
