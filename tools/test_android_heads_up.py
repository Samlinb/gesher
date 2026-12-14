#!/usr/bin/env python3
"""Build/run the production heads-up renderer fixture on an invisible Windows desktop.

Policy and activation boundaries are explicit stand-ins. No Android/JNI claim.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cxx', required=True)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--compile-only', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='gesher-heads-up-') as temp:
        output = args.output.resolve() if args.output else Path(temp) / 'android_heads_up_test.exe'
        output.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run([args.cxx, '-std=c++17', '-static', '-Wall', '-Wextra', '-Werror',
                        '-D_WIN32_WINNT=0x0A00', '-DWINVER=0x0A00', '-UNOGDI',
                        str(ROOT / 'tests/native/android_heads_up_test.cc'), '-o', str(output),
                        '-lgdiplus', '-lgdi32', '-luser32', '-lshell32', '-lole32', '-ladvapi32'], check=True)
        if not args.compile_only:
            subprocess.run([str(output)], check=True, timeout=30)


if __name__ == '__main__':
    main()
