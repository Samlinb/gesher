#!/usr/bin/env python3
"""Exercise the production broker socket-I/O include at native boundaries.

This is a deterministic host fixture, not a Windows native-runtime result.
The Windows component runs the same broker with actual Winsock and processes.
"""

import argparse
import hashlib
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--sanitize", action="store_true", help="enable address and undefined-behavior sanitizers")
    options = parser.parse_args()
    source = ROOT / "compat/binder/socket_io_broker.inc"
    print("Production broker I/O SHA256 " + hashlib.sha256(source.read_bytes()).hexdigest(), flush=True)
    broker = (ROOT / "compat/binder/binderd.cc").read_text()
    first, after = "bool TryCloseSocketHandles(", "\nstruct ImportedSocket {"
    if broker.count(first) != 1 or broker.count(after) != 1:
        raise ValueError("Ambiguous production paired-close boundary")
    close_body = broker[broker.index(first):broker.index(after, broker.index(first))]
    print("Production paired close SHA256 " + hashlib.sha256(close_body.encode()).hexdigest(), flush=True)
    first, after = "constexpr int kSolSocket =", "\n// --- named connections"
    if broker.count(first) != 1 or broker.count(after) != 1:
        raise ValueError("Ambiguous production pair-authentication boundary")
    pair_body = broker[broker.index(first):broker.index(after, broker.index(first))]
    print("Production pair authentication SHA256 " + hashlib.sha256(pair_body.encode()).hexdigest(), flush=True)
    first, after = "bool NativeUnixName(", "\nbool AbsoluteUnixName("
    if broker.count(first) != 1 or broker.count(after) != 1:
        raise ValueError("Ambiguous production Unix name boundary")
    name_body = broker[broker.index(first):broker.index(after, broker.index(first))]
    print("Production Unix name SHA256 " + hashlib.sha256(name_body.encode()).hexdigest(), flush=True)
    bound = (ROOT / "compat/binder/socket_bound_connect_broker.inc").read_text()
    bound_control = bound[bound.index("struct BoundNativeIo {"):bound.index("struct BoundConnect {")]
    bound_control += bound[bound.index("bool IsBoundSocketControl("):bound.index("size_t BoundProbeCapacity(")]
    print("Production bound owner control SHA256 " + hashlib.sha256(bound_control.encode()).hexdigest(), flush=True)
    with tempfile.TemporaryDirectory(prefix="gesher-broker-io-") as temporary:
        (Path(temporary) / "socket_bound_control_production.inc").write_text(bound_control)
        (Path(temporary) / "socket_handle_close_production.inc").write_text(close_body)
        (Path(temporary) / "socket_pair_authentication_production.inc").write_text(pair_body)
        (Path(temporary) / "socket_unix_name_production.inc").write_text(name_body)
        executable = Path(temporary) / "socket-io-broker"
        sanitizers = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer"] if options.sanitize else []
        subprocess.run(shlex.split(os.environ.get("CXX", "c++")) + [
            "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-fno-exceptions", "-pthread",
            "-I" + temporary, "-I" + str(ROOT / "compat/binder"), "-I" + str(ROOT / "compat/posix/src"),
            *sanitizers, str(ROOT / "tests/native/socket_io_broker_host.cc"), "-o", str(executable),
        ], check=True, timeout=120)
        subprocess.run([str(executable)], check=True, timeout=30)


if __name__ == "__main__":
    main()
