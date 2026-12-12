#!/usr/bin/env python3
"""Exercise production broker startup ordering at a stubbed Windows boundary.

The complete production main is compiled without changing its control flow.
The fixture verifies that an already-served device or a failed pipe creation
cannot clean hidden names belonging to an existing broker. This is a host
ordering test, not a Windows named-socket integration test.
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
    parser.add_argument('--source-ref')
    args = parser.parse_args()
    relative = 'compat/binder/binderd.cc'
    source = (subprocess.check_output(['git', 'show', args.source_ref + ':' + relative], cwd=ROOT).decode()
              if args.source_ref else (ROOT / relative).read_text())
    boundary = 'int main(int argc, char** argv) {'
    if source.count(boundary) != 1:
        raise RuntimeError('Production startup boundary is not unique')
    startup = source[source.index(boundary):].replace(boundary, 'int BrokerStartup(int argc, char** argv) {', 1)
    template = (ROOT / 'tests/native/binder_startup_host_test.cc.in').read_text()
    if template.count('@PRODUCTION_STARTUP@') != 1:
        raise RuntimeError('Startup fixture boundary is not unique')
    with tempfile.TemporaryDirectory(prefix='gesher-binder-startup-') as directory:
        work = Path(directory)
        generated = work / 'startup.cc'
        executable = work / 'startup'
        generated.write_text(template.replace('@PRODUCTION_STARTUP@', startup))
        subprocess.run(shlex.split(args.cxx) + ['-std=c++20', '-O1', '-Wall', '-Wextra', '-Werror',
                       '-fno-exceptions', '-pthread', str(generated), '-o', str(executable)],
                       check=True, timeout=60)
        return subprocess.run([str(executable)], check=False, timeout=10).returncode


if __name__ == '__main__':
    raise SystemExit(main())
