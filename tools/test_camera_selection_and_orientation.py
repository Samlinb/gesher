#!/usr/bin/env python3
# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
"""Verify production camera selection, orientation and feature reporting helpers."""
from __future__ import annotations

import argparse
import base64
import os
from pathlib import Path
import re
import subprocess
import tempfile

from test_install_metadata_comparison import method

ROOT = Path(__file__).resolve().parents[1]


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--java-home', type=Path, required=True)
    args = parser.parse_args()

    wc_src = (ROOT / 'app/java/com/gesher/server/WindowsCamera.java').read_text(encoding='utf-8')
    cs_src = (ROOT / 'app/java/com/gesher/server/CameraService.java').read_text(encoding='utf-8')
    pm_src = (ROOT / 'app/java/com/gesher/server/PackageManagerService.java').read_text(encoding='utf-8')

    constants = re.findall(r'static final String BOTH_PREFIX = [^;]+;', wc_src)
    if len(constants) != 1:
        raise ValueError('production camera selection prefix boundary changed')
    device_cache = re.findall(r'private static volatile List<Device> sDevices;', wc_src)
    if len(device_cache) != 1:
        raise ValueError('production camera device cache boundary changed')
    wc_parts = '\n'.join(constants + device_cache + [
        method(wc_src, 'public static final class Device'),
        method(wc_src, 'public static List<Device> devices()'),
        method(wc_src, 'static List<Device> resolveDevices('),
        method(wc_src, 'static String selectionKey(String windowsId)'),
    ])
    cs_parts = '\n'.join([
        method(cs_src, 'static int sensorOrientation(boolean rearFacing)'),
        method(cs_src, 'private static int displayDegrees()'),
    ])
    pm_parts = '\n'.join([
        method(pm_src, 'static void addCameraFeatures('),
        method(pm_src, 'private static void addFeature('),
    ])

    template = (ROOT / 'tests/java-performance/CameraSelectionOrientationHost.java.in').read_text(
        encoding='utf-8'
    )
    rendered = (
        template.replace('@WINDOWS_CAMERA@', wc_parts)
        .replace('@CAMERA_ORIENTATION@', cs_parts)
        .replace('@PM_CAMERA_FEATURES@', pm_parts)
    )
    with tempfile.TemporaryDirectory(prefix='gesher-camera-select-') as temporary:
        work = Path(temporary)
        java = work / 'CameraSelectionOrientationHost.java'
        java.write_text(rendered, encoding='utf-8')
        subprocess.run(
            [
                str(args.java_home / 'bin/javac'),
                '-J-XX:-UsePerfData',
                '-source', '11',
                '-target', '11',
                '-Xlint:-options',
                '-encoding', 'UTF-8',
                '-d', str(work),
                str(java),
            ],
            check=True,
            # javac's start-up alone can take most of a minute on a loaded runner.
            timeout=300,
        )
        run = [
            str(args.java_home / 'bin/java'),
            '-XX:-UsePerfData',
            '-Xmx24m',
            '-cp', str(work),
            'com.gesher.server.CameraSelectionOrientationHost',
        ]
        subprocess.run(run, check=True, timeout=60)

        # A fresh VM reads the real settings file through production devices(),
        # preserving getenv and the per-process cache instead of bypassing the reader.
        desktop = work / 'desktop'
        desktop.mkdir()
        setting = desktop / 'camera-rear'
        key = base64.urlsafe_b64encode(b'saved-camera').decode('ascii').rstrip('=')
        both = 'both:' + key
        cases = [
            ('missing setting', None, None, 'front'),
            ('saved rear', key, None, 'rear'),
            ('saved both', both, None, 'both'),
            ('BOM and whitespace', '\ufeff  ' + both + '\r\n', None, 'both'),
            ('prefix without key', 'both:', None, 'front'),
            ('repeated prefix', 'both:' + both, None, 'front'),
            ('invalid key', both + '!', None, 'front'),
            ('size limit', both.ljust(65536), None, 'both'),
            ('oversize setting', both.ljust(65537), None, 'front'),
            ('rear environment wins', both, key, 'rear'),
            ('both environment wins', key, both, 'both'),
            ('empty environment falls back', both, '', 'both'),
        ]
        for name, saved, selected, expected in cases:
            if saved is None:
                setting.unlink(missing_ok=True)
            else:
                setting.write_bytes(saved.encode('utf-8'))
            env = os.environ.copy()
            env.pop('GESHER_CAMERA_REAR_ID', None)
            env.pop('GESHER_CAMERA_TEST', None)
            env['GESHER_DESKTOP_RESOURCES'] = str(desktop)
            if selected is not None:
                env['GESHER_CAMERA_REAR_ID'] = selected
            result = subprocess.run(
                run + ['persisted', expected], env=env, text=True,
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60,
            )
            if result.returncode:
                raise AssertionError(f'Camera setting case {name!r} failed:\n{result.stdout}')
        print(f'Saved camera selection PASS: {len(cases)} cases')


if __name__ == '__main__':
    main()
