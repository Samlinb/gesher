#!/usr/bin/env python3
"""Exercise production named-stream source reporting at the Winsock boundary.

The exact RecvBuffers body and real Linux address conversion are compiled.
Native I/O follows Winsock's documented ignored source output for streams;
peer lookup is controlled to test successful reads, EOF and lookup failure.
Windows transport itself is covered by the unix_rights_test ELF fixture.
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
    parser.add_argument('--source-ref', help='Run against historical socket.cc bytes')
    args = parser.parse_args()
    path = 'compat/posix/src/socket.cc'
    source = (subprocess.check_output(['git', 'show', args.source_ref + ':' + path], cwd=ROOT, text=True)
              if args.source_ref else (ROOT / path).read_text())
    begin, end = 'ssize_t RecvBuffers(', '\nbool ToBuffers('
    if source.count(begin) != 1 or source.count(end) != 1:
        raise RuntimeError('Production receive boundary is not unique')
    body = source[source.index(begin):source.index(end, source.index(begin))]
    name_begin = 'int SharedUnixName(' if 'int SharedUnixName(' in source else 'bool SharedUnixName('
    name_end = '\n// An end of an AF_UNIX socketpair'
    names = (source[source.index(name_begin):source.index(name_end, source.index(name_begin))]
             if name_begin in source else '')
    public_begin = 'static int WriteSocketName('
    if public_begin not in source:
        public_begin = 'int getsockname('
    public = source[source.index(public_begin):source.index('\nint shutdown(', source.index(public_begin))]
    pair_begin = source.index('bool IsUnixPairEnd(')
    pair = source[pair_begin:source.index('\n}\n', pair_begin) + 3]
    template = (ROOT / 'tests/native/named_recvfrom_host_test.cc.in').read_text()
    if template.count('@RECV_BUFFERS@') != 1:
        raise RuntimeError('Receive fixture boundary is not unique')
    print('RECV_BUFFERS SHA256 ' + hashlib.sha256(body.encode()).hexdigest(), flush=True)
    print('SHARED_UNIX_NAME SHA256 ' + hashlib.sha256(names.encode()).hexdigest(), flush=True)
    with tempfile.TemporaryDirectory(prefix='gesher-named-recvfrom-') as temporary:
        folder = Path(temporary)
        generated, executable = folder / 'receive.cc', folder / 'receive'
        generated.write_text(template.replace('@RECV_BUFFERS@', body).replace('@SHARED_UNIX_NAME@', names)
                             .replace('@PUBLIC_NAMES@', pair + public))
        command = shlex.split(args.cxx) + [
            '-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-pthread',
            '-I' + str(ROOT / 'compat/posix/src'), str(generated), '-o', str(executable),
        ]
        if args.sanitize:
            command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
        subprocess.run(command, check=True, timeout=120)
        return subprocess.run([str(executable)], check=False, timeout=20).returncode


if __name__ == '__main__':
    raise SystemExit(main())
