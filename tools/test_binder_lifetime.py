#!/usr/bin/env python3
"""Native Windows broker pipe churn and in-flight participant ownership.

Compiles the whole production broker with test-only allocation accounting.
--source-ref runs the same churn assertions against an earlier broker.
"""
import argparse
import os
from pathlib import Path
import posixpath
import re
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
# binderd's brokered network and loopback relay translation units.
BROKER_NETWORK_SOURCES = ('compat/binder/brokered_network.cc', 'compat/binder/loopback_relay.cc')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'c++'))
    parser.add_argument('--aosp-dir', type=Path, required=True)
    parser.add_argument('--source-ref')
    parser.add_argument('--compile-only', action='store_true')
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    if args.compile_only and args.output is None:
        parser.error('--compile-only requires --output')
    if os.name != 'nt' and not args.compile_only:
        parser.error('This test executes real Windows named pipes')
    with tempfile.TemporaryDirectory(prefix='gesher-broker-life-') as directory:
        work = Path(directory)
        relative = 'compat/binder/binderd.cc'
        broker = ROOT / relative
        production = ROOT
        if args.source_ref:
            production = work
            copied = set()

            def snapshot(name):
                if name in copied:
                    return
                copied.add(name)
                data = subprocess.check_output(['git', 'show', args.source_ref + ':' + name], cwd=ROOT)
                target = work / name
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(data)
                for dependency in re.findall(r'^\s*#include\s+"([^"]+)"', data.decode(), re.MULTILINE):
                    child = posixpath.normpath(posixpath.join(posixpath.dirname(name), dependency))
                    if child.startswith('../'):
                        raise ValueError('Source include leaves the repository: ' + child)
                    snapshot(child)

            snapshot(relative)
            snapshot('compat/framework/app_container.cc')
            if (work / 'compat/posix/src/socket_shared.h').exists():
                snapshot('compat/posix/src/socket_shared.cc')
            for name in BROKER_NETWORK_SOURCES:
                snapshot(name)
            broker = production / relative
        support = [str(production / 'compat/framework/app_container.cc')]
        support += [str(production / name) for name in BROKER_NETWORK_SOURCES]
        if '#include "../posix/src/socket_shared.h"' in broker.read_text():
            support.append(str(production / 'compat/posix/src/socket_shared.cc'))
        source = work / 'lifetime.cc'
        template = (ROOT / 'tests/native/binder_lifetime_test.cc').read_text()
        usb_handler_present = 'void ServeUsbProtectedConnection(' in broker.read_text(encoding='utf-8')
        source.write_text(template.replace('@BROKER_SOURCE@', broker.as_posix()).replace(
            '@USB_HANDLER_REFERENCE@', '(void)&ServeUsbProtectedConnection;' if usb_handler_present else ''))
        binary = args.output.resolve() if args.output else work / 'lifetime.exe'
        binary.parent.mkdir(parents=True, exist_ok=True)
        # Match binderd's exception-enabled target: its real bounded resolver
        # worker catches allocation/thread failures even though this lifecycle
        # fixture exercises only Binder pipes and transactions.
        subprocess.run(shlex.split(args.cxx) + ['-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fexceptions', '-static', '-pthread',
                       '-D_WIN32_WINNT=0x0A00', '-DWINVER=0x0A00', '-DWIN32_LEAN_AND_MEAN', '-DNOMINMAX',
                       '-I' + str(ROOT / 'compat/posix/include'), '-idirafter', str(args.aosp_dir / 'bionic/libc/kernel/uapi'),
                       # binderd's sandbox mode (ADR 0090): its pipe descriptor and client checks.
                       str(source), *support, '-o', str(binary),
                       '-lbcrypt', '-ladvapi32', '-lole32', '-lws2_32', '-liphlpapi'], check=True, timeout=90)
        if not args.compile_only:
            subprocess.run([str(binary)], check=True, timeout=45)


if __name__ == '__main__':
    main()
