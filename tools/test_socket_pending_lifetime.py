#!/usr/bin/env python3
"""Exercise production pending-connect retirement with declared native boundaries.

The fixture forces a noncompleting native connect and actual capability loss.
Windows process coverage separately checks real sockets, child death and files.
"""
import argparse
import hashlib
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
    source = (ROOT / 'compat/binder/binderd.cc').read_text()
    first, after = 'void ReapSocketLifetimes() {', '\nvoid SocketLifetimeThread() {'
    if source.count(first) != 1 or source.count(after) != 1:
        raise ValueError('Ambiguous production lifetime collector boundary')
    body = source[source.index(first):source.index(after, source.index(first))]
    close_first, close_after = 'bool TryCloseSocketHandles(', '\nstruct ImportedSocket {'
    if source.count(close_first) != 1 or source.count(close_after) != 1:
        raise ValueError('Ambiguous production paired-close boundary')
    close_body = source[source.index(close_first):source.index(close_after, source.index(close_first))]
    fixture = (ROOT / 'tests/native/socket_pending_lifetime_host.cc.in').read_text()
    if fixture.count('@REAPER@') != 1 or fixture.count('@CLOSE_HANDLES@') != 1:
        raise ValueError('Ambiguous pending lifetime fixture marker')
    print('Production collector SHA256 ' + hashlib.sha256(body.encode()).hexdigest(), flush=True)
    print('Production paired close SHA256 ' + hashlib.sha256(close_body.encode()).hexdigest(), flush=True)
    with tempfile.TemporaryDirectory(prefix='gesher-pending-lifetime-') as directory:
        work = Path(directory)
        path = work / 'pending.cc'
        path.write_text(fixture.replace('@REAPER@', body).replace('@CLOSE_HANDLES@', close_body))
        binary = work / 'pending'
        command = shlex.split(args.cxx) + ['-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
            '-fno-exceptions', '-pthread', '-I' + str(ROOT / 'compat/binder'),
            '-I' + str(ROOT / 'compat/posix/src'), str(path), '-o', str(binary)]
        if args.sanitize:
            command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
        subprocess.run(command, check=True, timeout=120)
        return subprocess.run([str(binary)], check=False, timeout=15).returncode


if __name__ == '__main__':
    raise SystemExit(main())
