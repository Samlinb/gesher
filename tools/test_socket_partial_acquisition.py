#!/usr/bin/env python3
"""Exercise exact socket capability acquisition and deferred-close production code.

Win32 duplication, mapping and close boundaries are controlled. The actual
partial acquisition functions, capability owner, native close transaction and
retry worker execute; real Windows transport remains a separate component gate.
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


def between(source: str, first: str, after: str) -> str:
    if source.count(first) != 1:
        raise ValueError("ambiguous production boundary: " + first)
    start = source.index(first)
    return source[start:source.index(after, start)]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    source = {name: (ROOT / "compat/posix/src" / name).read_text()
              for name in ("internal.h", "socket.cc", "socket_state.cc", "winsock.cc", "unix_rights.cc", "binder.cc")}
    parts = {
        "@OWNER_DECL@": between(source["internal.h"], "class SocketCapabilityOwner {", "// A pinned transfer owns"),
        "@OWNER@": between(source["socket_state.cc"], "SocketCapabilityOwner::SocketCapabilityOwner()", "}  // namespace gesher\n"),
        "@PIN_DECL@": between(source["internal.h"], "struct SocketTransferPin {", "// 1: socket captured;"),
        "@PIN@": function(source["socket.cc"], "int gesher::PinSocketTransfer("),
        "@PIN_DESTRUCTOR@": function(source["socket.cc"], "gesher::SocketTransferPin::~SocketTransferPin()"),
        "@PREPARE@": function(source["socket.cc"], "int PrepareSharedSocket("),
        "@BIND@": function(source["socket_state.cc"], "void BindSharedSocket("),
        "@INITIALIZE@": function(source["socket_state.cc"], "bool InitializeSharedSocket("),
        "@DELIVERED@": function(source["unix_rights.cc"], "bool DuplicateDelivered("),
        "@BINDER@": function(source["binder.cc"], "bool ReceiveFds("),
        "@QUARANTINE@": between(source["winsock.cc"], "std::mutex g_failed_close_mutex;", "\n}  // namespace"),
        "@CLOSE@": function(source["winsock.cc"], "int Close(Socket s,"),
    }
    fixture = (ROOT / "tests/native/socket_partial_acquisition_host.cc.in").read_text()
    for marker, code in parts.items():
        if fixture.count(marker) != 1:
            raise ValueError("ambiguous fixture marker: " + marker)
        fixture = fixture.replace(marker, code)
        print(marker.strip("@") + " SHA256 " + hashlib.sha256(code.encode()).hexdigest(), flush=True)
    with tempfile.TemporaryDirectory(prefix="gesher-socket-acquisition-") as temporary:
        work = Path(temporary)
        source_file, binary = work / "test.cc", work / "test"
        source_file.write_text(fixture)
        command = shlex.split(args.cxx) + ["-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-fno-exceptions", "-pthread", "-I" + str(ROOT / "compat/posix/src")]
        if args.sanitize:
            command += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer"]
        subprocess.run(command + [str(source_file), "-o", str(binary)], check=True, timeout=120)
        return subprocess.run([str(binary)], check=False, timeout=30).returncode


if __name__ == "__main__":
    raise SystemExit(main())
