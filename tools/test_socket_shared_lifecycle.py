#!/usr/bin/env python3
"""Exercise production managed-I/O waits, close quarantine and shared options.

The native close/RPC/scheduling boundaries are controlled. Exact runtime
functions execute, including real pthread cancellation cleanup and atomic
shared flags. Real Windows transport remains the component suite's job.
"""
import argparse
import hashlib
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def function(source: str, signature: str) -> str:
    if source.count(signature) != 1:
        raise ValueError("ambiguous production function: " + signature)
    start = source.index(signature)
    return source[start:source.index("\n}\n", start) + 3]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    native = (ROOT / "compat/posix/src/winsock.cc").read_text()
    state = (ROOT / "compat/posix/src/socket_state.cc").read_text()
    shared = (ROOT / "compat/posix/src/socket_shared.cc").read_text()
    socket = (ROOT / "compat/posix/src/socket.cc").read_text()
    internal = (ROOT / "compat/posix/src/internal.h").read_text()
    capability_start = internal.index("class SocketCapabilityOwner {")
    capability_end = internal.index("\n};", capability_start) + 4
    owner_start = state.index("SocketCapabilityOwner::SocketCapabilityOwner()")
    owner_end = state.index("\n}  // namespace gesher", owner_start)
    queue_start = native.index("std::mutex g_failed_close_mutex;")
    queue_end = native.index("\n}  // namespace", queue_start)
    io_start = native.index("struct ManagedIoCaller {")
    io_end = native.index("\n}  // namespace", io_start)
    lease_start = state.index("SocketOperationLease::SocketOperationLease(")
    lease_end = state.index("\n}  // namespace", lease_start)
    replacements = {
        "@CAPABILITY_OWNER@": internal[capability_start:capability_end] + "\n" + state[owner_start:owner_end],
        "@QUARANTINE@": native[queue_start:queue_end],
        "@CLOSE@": function(native, "int Close(Socket s,"),
        "@LEASE@": state[lease_start:lease_end],
        "@CONNECT_ERROR@": function(state, "int SharedConnectError("),
        "@SHARED_CONNECTION@": function(native, "bool HasSharedConnection("),
        "@IO_MODE@": function(native, "int SocketIoMode("),
        "@AWAIT_CONNECT@": function(native, "int AwaitSharedConnect("),
        "@CONNECT@": function(native, "int ConnectShared("),
        "@REGISTER_NEW@": function(socket, "int RegisterNew("),
        "@SHARED_POLL@": function(native, "bool SharedPollSource(") + function(native, "SHORT SharedPollEvents("),
        "@MANAGED_IO@": native[io_start:io_end],
        "@IO_ENTRY@": function(native, "ptrdiff_t SendOwned(") + function(native, "ptrdiff_t RecvOwned("),
        "@SHUTDOWN@": function(socket, "int shutdown("),
        "@LINGER@": function(shared, "Linger View::GetLinger()") + function(shared, "void View::SetLinger("),
    }
    template = (ROOT / "tests/native/socket_shared_lifecycle_host.cc.in").read_text()
    for marker, body in replacements.items():
        if template.count(marker) != 1:
            raise ValueError("ambiguous fixture marker: " + marker)
        template = template.replace(marker, body)
        print(marker.strip("@") + " SHA256 " + hashlib.sha256(body.encode()).hexdigest(), flush=True)
    with tempfile.TemporaryDirectory(prefix="gesher-socket-shared-") as temporary:
        folder = Path(temporary)
        source, executable = folder / "test.cc", folder / "test"
        source.write_text(template)
        command = shlex.split(args.cxx) + ["-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                                          "-fno-exceptions", "-pthread", "-I" + str(ROOT / "compat/posix/src")]
        if args.sanitize:
            command += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer"]
        subprocess.run(command + [str(source), "-o", str(executable)], check=True, timeout=120)
        return subprocess.run([str(executable)], check=False, timeout=30).returncode


if __name__ == "__main__":
    raise SystemExit(main())
