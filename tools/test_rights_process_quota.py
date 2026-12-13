#!/usr/bin/env python3
"""Exercise the production per-process rights quota across session changes."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sanitize', action='store_true')
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'c++'))
    args = parser.parse_args()
    source = (ROOT / 'compat/binder/binderd.cc').read_text()
    first = source.index('std::map<uint64_t, uint64_t> g_rights_sender_in_flight;')
    quota = source[first:source.index('// Each rights connection', first)]
    first = source.index('void ForgetInFlight(RightsGroup* group)')
    release = source[first:source.index("// Winsock's own calls", first)]
    fixture = (ROOT / 'tests/native/rights_process_quota_host.cc.in').read_text()
    fixture = fixture.replace('@QUOTA@', quota).replace('@RELEASE@', release)
    with tempfile.TemporaryDirectory(prefix='gesher-rights-quota-') as directory:
        work = Path(directory)
        (work / 'quota.cc').write_text(fixture)
        command = shlex.split(args.cxx) + ['-std=c++20', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
                  '-fno-exceptions', str(work / 'quota.cc'), '-o', str(work / 'quota')]
        if args.sanitize:
            command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
        subprocess.run(command, check=True, timeout=60)
        return subprocess.run([str(work / 'quota')], check=False, timeout=10).returncode


if __name__ == '__main__':
    raise SystemExit(main())
