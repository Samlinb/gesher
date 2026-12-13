#!/usr/bin/env python3
"""Exercise production named-stream registration and slot-cache transitions.

The host fixture substitutes native address lookup and broker replies. It
executes the exact StreamSlots body, including concurrent publication, but
does not qualify Windows AF_UNIX connect completion or descriptor transport.
"""
import argparse
import hashlib
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "g++"))
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--source-ref", help="Run the fixture against historical winsock.cc bytes")
    args = parser.parse_args()
    path = "compat/posix/src/winsock.cc"
    source = (subprocess.check_output(["git", "show", args.source_ref + ":" + path], cwd=ROOT).decode()
              if args.source_ref else (ROOT / path).read_text())
    # The function alone, through its closing brace at the top level: what
    # follows it in winsock.cc (the datagram relay) is not part of the fixture.
    first, close = "bool StreamSlots(", "\n}\n"
    if source.count(first) != 1:
        raise ValueError("ambiguous stream-slots boundary")
    start = source.index(first)
    end = source.find(close, start)
    if end < 0:
        raise ValueError("unterminated stream-slots body")
    body = source[start:end + len(close)]
    shared_path = "compat/posix/src/socket_state.cc"
    if args.source_ref:
        historical = subprocess.run(["git", "show", args.source_ref + ":" + shared_path], cwd=ROOT,
                                    text=True, capture_output=True, check=False)
        shared_source = historical.stdout if historical.returncode == 0 else ""
    else:
        shared_source = (ROOT / shared_path).read_text()
    signature = "bool SharedStreamSlots("
    if signature in shared_source:
        start = shared_source.index(signature)
        shared_body = shared_source[start:shared_source.index("\n}\n", start) + 3]
    else:
        shared_body = "bool SharedStreamSlots(Socket, SocketDescription&, uint32_t*, uint32_t*) { return errno = EOPNOTSUPP, false; }"
    template = (ROOT / "tests/native/named_stream_slots_host.cc.in").read_text()
    if template.count("@STREAM_SLOTS@") != 1 or template.count("@SHARED_STREAM_SLOTS@") != 1:
        raise ValueError("ambiguous stream-slots fixture boundary")
    template = template.replace("@STREAM_SLOTS@", body).replace("@SHARED_STREAM_SLOTS@", shared_body)
    print("STREAM_SLOTS SHA256 " + hashlib.sha256(body.encode()).hexdigest(), flush=True)
    print("SHARED_STREAM_SLOTS SHA256 " + hashlib.sha256(shared_body.encode()).hexdigest(), flush=True)
    with tempfile.TemporaryDirectory(prefix="gesher-named-stream-slots-") as temporary:
        folder = Path(temporary)
        generated, executable = folder / "test.cc", folder / "test"
        generated.write_text(template)
        command = shlex.split(args.cxx) + ["-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-pthread"]
        if args.sanitize:
            command += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
        subprocess.run(command + [str(generated), "-o", str(executable)], check=True, timeout=120)
        env = os.environ.copy()
        if args.sanitize:
            env["UBSAN_OPTIONS"] = "halt_on_error=1:" + env.get("UBSAN_OPTIONS", "")
        subprocess.run([str(executable)], check=True, env=env, timeout=15)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
