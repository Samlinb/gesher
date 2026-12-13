#!/usr/bin/env python3
"""Run exact SCM_RIGHTS delivery code with declared pipe/handle boundaries.

The host adapters expose acquisition order, lost replies, partial duplication,
and ownership during acknowledgment. Real Windows socket/broker execution is
provided separately by unix-rights-lifetime-component and the full guest CI.
"""
from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def between(source: str, first: str, after: str) -> str:
    if source.count(first) != 1 or source.count(after) != 1:
        raise ValueError(f"Ambiguous production boundary: {first}")
    return source[source.index(first):source.index(after, source.index(first))]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    source = (ROOT / "compat/posix/src/unix_rights.cc").read_text()
    internal = (ROOT / "compat/posix/src/internal.h").read_text()
    state = (ROOT / "compat/posix/src/socket_state.cc").read_text()
    wire = (ROOT / "compat/posix/src/binder_wire.h").read_bytes()
    parts = {
        "@CAPABILITY_OWNER_DECL@": between(internal, "class SocketCapabilityOwner {", "// A pinned transfer owns"),
        "@CAPABILITY_OWNER@": between(state, "SocketCapabilityOwner::SocketCapabilityOwner()", "}  // namespace gesher\n"),
        "@PIPE_IO@": between(source, "bool ReadExact(HANDLE pipe,", "std::string Device() {"),
        "@CALL@": between(source, "bool Call(Request& request,", "// Sockets a discarding receive took"),
        "@DELIVERY@": between(source, "// Sockets a discarding receive took", "// A view of one of the broker"),
        "@IO_PIN@": between(source, "bool PutSocketPin(Request& request,", "int ReadStatus(Reply& reply)"),
        "@IO_TYPES@": between(source, "constexpr size_t kSocketIoChunk", "int PrepareSocketSend("),
        "@IO_SEND@": between(source, "ptrdiff_t SendPreparedSocket(", "int PrepareSocketReceive("),
        "@IO_RECEIVE@": between(source, "ptrdiff_t ReceivePreparedSocket(", "bool IsHiddenUnixName("),
    }
    first = source.index("bool TakeQueue(uint32_t op,")
    parts["@TAKE@"] = source[first:source.index("\n}\n", first) + 3]
    fixture = (ROOT / "tests/native/unix_rights_delivery_host.cc.in").read_text()
    for marker, value in parts.items():
        if fixture.count(marker) != 1:
            raise ValueError(f"Ambiguous fixture marker: {marker}")
        fixture = fixture.replace(marker, value)
    print("SCM_RIGHTS transport SHA256 " + hashlib.sha256(source.encode()).hexdigest(), flush=True)
    with tempfile.TemporaryDirectory(prefix="gesher-rights-delivery-") as directory:
        work = Path(directory)
        (work / "binder_wire.h").write_bytes(wire)
        (work / "delivery.cc").write_text(fixture)
        binary = work / "delivery"
        command = shlex.split(args.cxx) + ["-std=c++20", "-O2", "-g", "-Wall", "-Wextra", "-Werror",
            "-fno-exceptions", "-pthread", str(work / "delivery.cc"), "-o", str(binary)]
        if args.sanitize:
            command += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-fno-omit-frame-pointer"]
        subprocess.run(command, check=True, timeout=120)
        return subprocess.run([str(binary)], check=False, timeout=30).returncode


if __name__ == "__main__":
    raise SystemExit(main())
