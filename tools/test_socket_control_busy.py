#!/usr/bin/env python3
"""Exercise production bind/listen/shutdown busy admission, pinning and cancellation.

The actual public entries, RPC wrappers, bounded retry loop and pipe framing
execute against deterministic handle/pipe/scheduling boundaries. Native broker
execution remains covered by the Windows component and public socket suites.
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
    source = (ROOT / "compat/posix/src/unix_rights.cc").read_text()
    socket = (ROOT / "compat/posix/src/socket.cc").read_text()
    parts = {
        "@PIPE@": between(source, "bool ReadExact(HANDLE pipe,", "std::string Device() {"),
        "@CALL@": function(source, "bool Call(Request& request,"),
        "@BAD_REPLY@": function(source, "bool BadReply()"),
        "@PUT_PIN@": function(source, "bool PutSocketPin("),
        "@CONTROL@": function(source, "int CallSocketControl("),
        "@MANAGED_BIND@": function(source, "int ManagedSocketBind("),
        "@MANAGED_LISTEN@": function(source, "int ManagedSocketListen("),
        "@MANAGED_SHUTDOWN@": function(source, "int ManagedSocketShutdown("),
        "@OUTER_CLEANUP@": function(socket, "void ReleaseSocketControlCaller("),
        "@BIND@": function(socket, "int bind("),
        "@LISTEN@": function(socket, "int listen("),
        "@SHUTDOWN@": function(socket, "int shutdown("),
    }
    fixture = (ROOT / "tests/native/socket_control_busy_host.cc.in").read_text()
    for marker, code in parts.items():
        if fixture.count(marker) != 1:
            raise ValueError("ambiguous fixture marker: " + marker)
        fixture = fixture.replace(marker, code)
        print(marker.strip("@") + " SHA256 " + hashlib.sha256(code.encode()).hexdigest(), flush=True)
    with tempfile.TemporaryDirectory(prefix="gesher-socket-control-") as temporary:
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
