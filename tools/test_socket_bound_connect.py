#!/usr/bin/env python3
"""Run the exact bound-connect producer against declared native boundaries.

The controlled Winsock implementation models queued bytes, accepted ordering,
real handle ownership and the documented successful abortive-close guarantee.
Actual Windows component tests separately establish that native prerequisite.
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
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()
    broker = (ROOT / 'compat/binder/binderd.cc').read_text()
    spans = {
        'helpers': ('bool CloseNativeSocket(HANDLE native) {', '\nconstexpr int kSolSocket ='),
        'close': ('bool TryCloseSocketHandles(', '\nstruct ImportedSocket {'),
        'pending': ('struct PendingAccepted {', '\nstruct ManagedConnect {'),
        'names': ('bool NativeUnixName(', '\nbool AbsoluteUnixName('),
        'publish': ('void PublishUnixName(', '\nint32_t ManagedBind('),
        'backlog': ('void PublishBacklog(', '\nint32_t ManagedListen('),
        'accept': ('std::shared_ptr<PendingAccepted> NewAccepted(', '\nstd::string NewManagedName('),
        'deliver': ('int32_t ManagedAccept(', '\nbool ProgressManagedConnects('),
        'reaper': ('void ReapSocketLifetimes() {', '\nvoid SocketLifetimeThread() {'),
    }
    with tempfile.TemporaryDirectory(prefix='gesher-bound-connect-') as directory:
        work = Path(directory)
        for name, (first, after) in spans.items():
            if broker.count(first) != 1 or broker.count(after) != 1:
                raise ValueError('Ambiguous production span: ' + name)
            body = broker[broker.index(first):broker.index(after, broker.index(first))]
            (work / ('bound_' + name + '_production.inc')).write_text(body)
            print('Production ' + name + ' SHA256 ' + hashlib.sha256(body.encode()).hexdigest(), flush=True)
        source = ROOT / 'compat/binder/socket_bound_connect_broker.inc'
        print('Production bound connect SHA256 ' + hashlib.sha256(source.read_bytes()).hexdigest(), flush=True)
        binary = work / 'bound-connect'
        command = shlex.split(os.environ.get('CXX', 'c++')) + [
            '-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fno-exceptions', '-pthread',
            '-I' + directory, '-I' + str(ROOT / 'compat/binder'), '-I' + str(ROOT / 'compat/posix/src'),
            str(ROOT / 'tests/native/socket_bound_connect_host.cc'), '-o', str(binary)]
        if args.sanitize:
            command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
        subprocess.run(command, check=True, timeout=120)
        subprocess.run([str(binary)], check=True, timeout=30)


if __name__ == '__main__':
    main()
