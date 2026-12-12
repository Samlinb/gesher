#!/usr/bin/env python3
"""Check production named-sweep retirement against connection slot recycling.

This host fixture applies actual broker snapshot results to ordinary synthetic
connection states. Windows polling and handle duplication are outside its scope.
"""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]


def section(source: str, begin: str, end: str) -> str:
    if source.count(begin) != 1 or source.count(end) != 1:
        raise RuntimeError('Production snapshot boundary is not unique: ' + begin)
    return source[source.index(begin):source.index(end, source.index(begin))]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'c++'))
    parser.add_argument('--negative-control', action='store_true')
    args = parser.parse_args()
    source = (ROOT / 'compat/binder/binderd.cc').read_text()
    probe = section(source, 'struct NamedProbe {', '// Stream queues whose receiving end is gone')
    apply = section(source, '  std::set<uint64_t> dead_named;', '  bool again = !table;')
    if args.negative_control:
        guard = 'if (current == g_named_slots.end() || current->second != probe.connection) continue;'
        if apply.count(guard) != 1:
            raise RuntimeError('Production snapshot identity guard is not unique')
        apply = apply.replace(guard, '(void)current;')
    template = (ROOT / 'tests/native/named_sweep_snapshot_host_test.cc.in').read_text()
    for marker, replacement in (('@PRODUCTION_PROBE@', probe), ('@PRODUCTION_APPLY@', apply)):
        if template.count(marker) != 1:
            raise RuntimeError('Snapshot fixture boundary is not unique: ' + marker)
        template = template.replace(marker, replacement)
    with tempfile.TemporaryDirectory(prefix='gesher-named-snapshot-') as directory:
        work = Path(directory)
        generated = work / 'snapshot.cc'
        executable = work / 'snapshot'
        generated.write_text(template)
        subprocess.run(shlex.split(args.cxx) + ['-std=c++20', '-O1', '-Wall', '-Wextra', '-Werror',
                       '-fno-exceptions', '-pthread', str(generated), '-o', str(executable)],
                       check=True, timeout=60)
        return subprocess.run([str(executable)], check=False, timeout=10).returncode


if __name__ == '__main__':
    raise SystemExit(main())
