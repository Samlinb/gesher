#!/usr/bin/env python3
"""Check production named-stream I/O ordering around broker registration.

Native I/O and broker availability are controlled host dependencies; the
production send, stream receive, position update and chunking bodies execute.
This does not qualify Windows transport or actual descriptor duplication.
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
    template = (ROOT / "tests/native/named_stream_io_host.cc.in").read_text()
    for marker, signature in (
        ("@STREAM_RECEIVED@", "void StreamReceived("),
        ("@FIRST_BYTES@", "void FirstBytes("),
        ("@RECV_STREAM@", "ptrdiff_t RecvUnixStream("),
        ("@SEND_BODY@", "static ptrdiff_t SendOwnedBody("),
    ):
        if source.count(signature) != 1 or template.count(marker) != 1:
            raise ValueError("ambiguous production function boundary: " + marker)
        start = source.index(signature)
        body = source[start:source.index("\n}\n", start) + 3]
        template = template.replace(marker, body)
        print(marker.strip("@") + " SHA256 " + hashlib.sha256(body.encode()).hexdigest(), flush=True)
    with tempfile.TemporaryDirectory(prefix="gesher-named-stream-io-") as temporary:
        folder = Path(temporary)
        generated, executable = folder / "test.cc", folder / "test"
        generated.write_text(template)
        command = shlex.split(args.cxx) + ["-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-pthread"]
        if args.sanitize:
            command += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
        subprocess.run(command + [str(generated), "-o", str(executable)], check=True, timeout=120)
        subprocess.run([str(executable)], check=True, timeout=15)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
