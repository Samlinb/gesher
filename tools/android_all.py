# Copyright (C) 2026 The Gesher Authors
# SPDX-License-Identifier: Apache-2.0
"""Robolectric's android-all 16 jar from Maven Central, pinned by SHA-256.

Host contracts compile unchanged production classes against AOSP's own
android.content/android.net value classes (Intent, IntentFilter, Uri, Bundle,
ResolveInfo, ...) from this jar: android-16 framework bytecode, run on JDK 21.
Only pure-Java classes are usable; anything reaching a native method is not.
"""
from __future__ import annotations

import hashlib
import os
from pathlib import Path
import subprocess
import tempfile

VERSION = '16-robolectric-13921718'
ARTIFACT = ('org/robolectric/android-all/' + VERSION
            + '/android-all-' + VERSION + '.jar')
ORIGINS = ('https://repo1.maven.org/maven2',
           'https://repo.maven.apache.org/maven2',
           'https://maven-central.storage-download.googleapis.com/maven2')
URL = ORIGINS[0] + '/' + ARTIFACT
SHA256 = '8b74a0a137330658d2f33f0dc715d42734f74ba8b2d7014fc2e95aa40d3f682d'


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open('rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            digest.update(block)
    return digest.hexdigest()


def jar(explicit: Path | None = None) -> Path:
    """The verified jar: `explicit`, else the cache, else a fresh download."""
    if explicit is not None:
        if _sha256(explicit) != SHA256:
            raise SystemExit(f'{explicit}: SHA-256 is not android-all {VERSION}')
        return explicit
    cache = Path(os.environ.get('GESHER_ANDROID_ALL_CACHE',
                                Path.home() / '.cache' / 'gesher'))
    path = cache / ('android-all-' + VERSION + '.jar')
    if path.exists() and _sha256(path) == SHA256:
        return path
    cache.mkdir(parents=True, exist_ok=True)
    errors = []
    for origin in ORIGINS:
        url = origin + '/' + ARTIFACT
        # One bounded transfer per fixed origin. curl's whole-transfer bound
        # also covers a peer trickling data; the private temporary directory
        # keeps concurrent fetchers and failed transfers out of the cache.
        with tempfile.TemporaryDirectory(prefix='android-all-', dir=cache) as temporary:
            partial = Path(temporary) / path.name
            try:
                subprocess.run(['curl', '--fail', '--silent', '--show-error', '--location',
                                '--connect-timeout', '20', '--max-time', '300',
                                '--output', str(partial), url], check=True, timeout=330,
                               capture_output=True)
            except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as error:
                errors.append(f'{url}: {error}')
                continue
            # A content mismatch is a failure, not a reason to trust another
            # response or the pre-existing invalid cache entry.
            if _sha256(partial) != SHA256:
                raise SystemExit(f'{url}: SHA-256 mismatch')
            partial.replace(path)
            return path
    raise SystemExit(f'Cannot acquire verified android-all {VERSION}:\n' + '\n'.join(errors))
