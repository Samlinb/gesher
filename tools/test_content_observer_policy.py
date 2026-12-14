#!/usr/bin/env python3
# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
"""Exercise production observer admission, selection, delivery and grant retirement.

The complete observer portion of ContentService, its URI matcher, UriGrants'
authorization/owner methods and UriPermissionModes are compiled unchanged.
Android value objects, Binder identity/death, package metadata and provider
registration are explicit host boundaries. This does not execute Android IPC or
providers; ContentSecurityTest supplies the separate Windows/ART integration gate.
"""
from __future__ import annotations

import argparse
import hashlib
from pathlib import Path
import re
import subprocess
import tempfile

from test_install_metadata_comparison import method

ROOT = Path(__file__).resolve().parents[1]


def read(name: str, ref: str | None) -> str:
    path = 'app/java/com/gesher/server/' + name + '.java'
    source = (subprocess.check_output(['git', 'show', ref + ':' + path], cwd=ROOT,
                                     text=True) if ref else (ROOT / path).read_text(encoding='utf-8'))
    print(name + ' production SHA256 ' + hashlib.sha256(source.encode()).hexdigest(), flush=True)
    return source


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--java-home', type=Path, required=True)
    parser.add_argument('--source-ref', help='Run the same assertions against prior production sources')
    parser.add_argument('--grants-source-ref', help='Use prior UriGrants with the current service')
    args = parser.parse_args()
    service = read('ContentService', args.source_ref)
    boundary = '    // --- sync (SyncManager)'
    if service.count(boundary) != 1:
        raise ValueError('production observer/sync boundary changed')
    service = service[service.index('final class ContentService'):service.index(boundary)] + '\n' + '\n'.join([
        method(service, 'static boolean matches(Uri registered,'),
        method(service, 'private static boolean same(String a, String b)'),
    ]) + '\n}'
    service = service.replace('final class ContentService', 'static final class ContentService', 1)

    grants = read('UriGrants', args.grants_source_ref or args.source_ref)
    grant_methods = '\n\n'.join(method(grants, signature) for signature in (
        'private record GrantIdentity(', 'private static final class Source',
        'private static final class Permission', 'static Uri checkedUri(',
        'private static boolean matches(Uri granted,', 'private boolean current(ApkPackage pkg)',
        'private Source source(String authority)', 'private boolean current(Source source, Uri uri)',
        'private boolean current(Permission permission)',
        'private boolean current(Permission permission, Source source)',
        'private boolean installedParticipants(Permission permission)',
        'private void retireStaleTransientsLocked(',
        'private boolean holdsLocked(int uid, Source source, Uri uri, int flags, boolean requirePrefix)',
        'private boolean holdsLocked(int uid, Source source, Uri uri, int flags, boolean requirePrefix,',
        'public boolean canAccess(ApkPackage target,', 'String observeRefusal(',
        'private boolean hasDirectAccess(', 'private boolean granted(',
        'private boolean directAllowed(', 'boolean hasAny(',
        'private boolean revokeLocked(', 'private void unindexOwnerLocked(',
    ))
    modes = read('UriPermissionModes', args.source_ref)
    modes = re.sub(r'^package .*;\n|^import .*;\n', '', modes, flags=re.MULTILINE)
    modes = modes.replace('final class UriPermissionModes', 'static final class UriPermissionModes', 1)
    harness = (ROOT / 'tests/uri/ContentObserverPolicyHost.java.in').read_text(encoding='utf-8')
    for marker, source in (('@CONTENT_SERVICE@', service), ('@URI_GRANTS@', grant_methods),
                           ('@URI_MODES@', modes)):
        if harness.count(marker) != 1:
            raise ValueError('fixture source boundary changed: ' + marker)
        harness = harness.replace(marker, source)
    with tempfile.TemporaryDirectory(prefix='gesher-observer-policy-') as temporary:
        work = Path(temporary)
        source = work / 'ContentObserverPolicyHost.java'
        source.write_text(harness, encoding='utf-8')
        subprocess.run([str(args.java_home / 'bin/javac'), '-J-XX:-UsePerfData', '-Xlint:all',
                        '-Werror', '-encoding', 'UTF-8', '-d', str(work), str(source)],
                       check=True, timeout=60)
        subprocess.run([str(args.java_home / 'bin/java'), '-XX:-UsePerfData', '-Xmx64m',
                        '-cp', str(work), 'ContentObserverPolicyHost'], check=True, timeout=30)


if __name__ == '__main__':
    main()
