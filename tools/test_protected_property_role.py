#!/usr/bin/env python3
"""Execute the exact property-write role predicate with a real Windows lowbox token.

The authenticated role publisher is an explicit fixture boundary. No Java, full
property mapping, service authentication or installed-runtime success is claimed.
"""
import argparse
import hashlib
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
(ROOT/'out/qa-independent').mkdir(parents=True, exist_ok=True)
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--cxx', required=True)
p.add_argument('--source-ref')
p.add_argument('--expect-bootstrap-failure', action='store_true')
a = p.parse_args()
path = 'compat/posix/src/system_properties.cc'
s = subprocess.check_output(['git', 'show', f'{a.source_ref}:{path}'], cwd=ROOT, text=True) if a.source_ref else (ROOT/path).read_text()
start = 'bool WritableProcess() {'
end = '// Deliberately leaked:'
assert s.count(start) == 1 and s.count(end) == 1
body = s[s.index(start):s.index(end)]
print('Exact production predicate SHA256=' + hashlib.sha256(body.encode()).hexdigest(), flush=True)
fixture = (ROOT/'tests/native/protected_property_role_test.cc.in').read_text()
assert fixture.count('@PREDICATE@') == 1
with tempfile.TemporaryDirectory(prefix='property-role-', dir=ROOT/'out/qa-independent') as td:
    work = Path(td)
    source = work/'role.cc'
    source.write_text(fixture.replace('@PREDICATE@', body))
    exe = work/'role.exe'
    if Path(a.cxx).name.lower() in ('cl', 'cl.exe'):
        command = [a.cxx, '/nologo', '/std:c++20', '/EHsc', '/W4', '/WX', '/MT', str(source), '/Fe:' + str(exe), '/link', 'userenv.lib', 'advapi32.lib']
    else:
        command = [a.cxx, '-std=c++20', '-O2', '-Wall', '-Wextra', '-Werror', '-static', '-municode', str(source), '-luserenv', '-ladvapi32', '-o', str(exe)]
    subprocess.run(command, check=True, cwd=work)
    result = subprocess.run([str(exe)], timeout=30, capture_output=True, text=True)
    print(result.stdout, end='')
    print(result.stderr, end='')
    if a.expect_bootstrap_failure:
        if not a.source_ref: p.error('--expect-bootstrap-failure requires --source-ref')
        assert result.returncode == 1 and result.stdout.strip() == 'Real lowbox property role: wait=0 exit=4', 'historical control did not reproduce the intended defect'
        print('Historical control reproduced exact post-authentication denial')
        raise SystemExit(0)
    raise SystemExit(result.returncode)
