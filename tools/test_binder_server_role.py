#!/usr/bin/env python3
"""Exercise the production Binder role guard with real Windows child tokens."""
import argparse
from pathlib import Path
import subprocess
import tempfile
ROOT = Path(__file__).resolve().parents[1]
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--cxx', default='cl')
p.add_argument('--source-ref')
p.add_argument('--expect-rejection-failure', action='store_true')
a = p.parse_args()
if a.expect_rejection_failure and not a.source_ref:
    p.error('--expect-rejection-failure requires --source-ref')
with tempfile.TemporaryDirectory(prefix='binder-role-') as td:
    work = Path(td)
    exe = work / 'binder-role.exe'
    source = ROOT / 'tests/native/binder_server_role_test.cc'
    if a.source_ref:
        header = work / 'binder_endpoint.h'
        header.write_bytes(subprocess.check_output(['git', 'show',
            a.source_ref + ':compat/posix/include/gesher/binder_endpoint.h'], cwd=ROOT))
        for name in ('audio_device_state.h', 'binder_bootstrap.h', 'windows_process_identity.h'):
            (work / name).write_bytes(subprocess.check_output(['git', 'show',
                a.source_ref + ':compat/posix/include/gesher/' + name], cwd=ROOT))
        candidate = work / 'role.cc'
        candidate.write_text(source.read_text(encoding='utf-8-sig').replace(
            '../../compat/posix/include/gesher/binder_endpoint.h', header.as_posix()))
        source = candidate
    subprocess.run([a.cxx, '/nologo', '/std:c++20', '/EHsc', '/W4', '/WX', '/MT',
                    '/D_WIN32_WINNT=0x0A00', '/DNOMINMAX',
                    str(source), '/Fe:' + str(exe),
                    '/link', 'advapi32.lib', 'userenv.lib'], cwd=work, check=True, timeout=90)
    result = subprocess.run([str(exe)], cwd=work, capture_output=True, text=True, timeout=45)
    print(result.stdout, end='')
    print(result.stderr, end='')
    if a.expect_rejection_failure:
        if result.returncode != 1 or 'lowbox=0 wait=0 exit=0' not in result.stdout or 'lowbox=1 wait=0 exit=11' not in result.stdout:
            raise RuntimeError('Historical control did not reproduce exact forged-lowbox authorization')
        print('Historical control reproduced exact forged-lowbox role authorization')
    else:
        result.check_returncode()
