#!/usr/bin/env python3
"""Run the production arrow-key touch joystick (compat/input/arrow_joystick.h)
on the host: which arrow and mouse events become touch contacts, and where."""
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
    with tempfile.TemporaryDirectory(prefix='gesher-arrow-joystick-') as temp:
        executable = Path(temp) / 'probe'
        command = shlex.split(args.cxx) + [
            '-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
            '-I', str(ROOT / 'compat/input'), '-I', str(ROOT / 'compat/hwui/window'),
            str(ROOT / 'tests/input/arrow_joystick_host_test.cc'), '-o', str(executable)]
        if args.sanitize:
            command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-fno-omit-frame-pointer']
        subprocess.run(command, check=True, timeout=120)
        return subprocess.run([str(executable)], timeout=30).returncode


if __name__ == '__main__':
    raise SystemExit(main())
