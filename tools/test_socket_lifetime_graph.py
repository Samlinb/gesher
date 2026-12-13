#!/usr/bin/env python3
"""Exercise the production canonical socket reachability rule on the host.

The native handle-count and I/O boundaries require the Windows process fixture;
this executable verifies graph roots, in-flight ownership, cycles, and backlog.
"""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'c++'))
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='gesher-socket-lifetime-') as directory:
        executable = Path(directory) / 'lifetime'
        command = shlex.split(args.cxx) + [
            '-std=c++20', '-O1', '-Wall', '-Wextra', '-Werror', '-fno-exceptions',
            str(ROOT / 'tests/native/socket_lifetime_graph_test.cc'), '-o', str(executable)
        ]
        if args.sanitize:
            command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-fno-omit-frame-pointer']
        subprocess.run(command, check=True, timeout=60)
        return subprocess.run([str(executable)], check=False, timeout=10).returncode


if __name__ == '__main__':
    raise SystemExit(main())
