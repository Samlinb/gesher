#!/usr/bin/env python3
# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
"""Run exact Camera2 capture-loop/open methods at declared device/framework seams.

The configuration-time open (endConfigure) and the first request's retry of a
failed open run through the same production methods.

Real Java maps, locking, iteration and production delivery/control flow remain.
Native capture, framework metadata/surfaces, callbacks and request admission are
adapters. Counts describe map queries in the loop, not physical-camera latency.
--source-ref validates old behavior; --measure omits the redundant-scan gate.
"""
from __future__ import annotations

import argparse
import hashlib
from pathlib import Path
import subprocess
import tempfile

from test_install_metadata_comparison import method

ROOT = Path(__file__).resolve().parents[1]


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--java-home', type=Path, required=True)
    parser.add_argument('--source-ref')
    parser.add_argument('--measure', action='store_true')
    args = parser.parse_args()
    path = 'app/java/com/gesher/server/CameraDeviceUser.java'
    source = subprocess.check_output(['git', 'show', args.source_ref + ':' + path],
                                     cwd=ROOT, text=True) if args.source_ref else (
                                         ROOT / path).read_text(encoding='utf-8')
    exact = '\n'.join(method(source, marker) for marker in (
        'private void captureFrames()',
        'private Size configuredSize()',
        'private void openForConfiguration()',
        'private void open(Size size)',
        'private static final class CaptureTiming',
    ))
    capture_failure = 'private static int captureFailure(Frame frame)'
    has_capture_failure = capture_failure in source
    if has_capture_failure:
        exact += '\n' + method(source, capture_failure)
    open_wait = 'private boolean awaitOpenLocked(Thread capture, long waitMs)'
    has_open_wait = open_wait in source
    if has_open_wait:
        exact += '\n' + method(source, open_wait)
    # Since #56 C01 a request's AE target FPS range selects the native rate.
    rate = 'private void applyRequestedRate(Frame f)'
    has_rate = rate in source
    if has_rate:
        exact += '\n' + method(source, rate)
    print('Camera2 capture dispatch production SHA256', hashlib.sha256(exact.encode()).hexdigest(), flush=True)
    fixture = (ROOT / 'tests/java-performance/Camera2CaptureDispatchHost.java.in').read_text(encoding='utf-8')
    if not has_open_wait:  # an older source: the fixture's open-wait checks are skipped
        exact += '\n    private boolean awaitOpenLocked(Thread capture, long waitMs) { throw new AssertionError(); }'
    fixture = fixture.replace('@PRODUCTION@', exact).replace('@SCAN_GATE@', str(not args.measure).lower())
    fixture = fixture.replace('@POST_CAPTURE_ERROR@', '4' if has_capture_failure else '3')
    fixture = fixture.replace('@REQUIRE_ATTRIBUTION@', str(not args.source_ref).lower())
    fixture = fixture.replace('@OPEN_WAIT@', str(has_open_wait).lower())
    fixture = fixture.replace('@RATE@', str(has_rate).lower())
    fixture = fixture.replace('@ADMITTED_TARGETS@', str('f.request.targets' in exact).lower())
    with tempfile.TemporaryDirectory(prefix='gesher-camera2-dispatch-') as temporary:
        work = Path(temporary)
        target = work / 'Camera2CaptureDispatchHost.java'
        target.write_text(fixture, encoding='utf-8')
        subprocess.run([str(args.java_home / 'bin/javac'), '-J-XX:-UsePerfData', '-encoding', 'UTF-8',
                        '-d', str(work), str(target)], check=True, timeout=60)
        subprocess.run([str(args.java_home / 'bin/java'), '-XX:-UsePerfData', '-Xmx128m',
                        '-cp', str(work), 'com.gesher.server.Camera2CaptureDispatchHost'],
                       check=True, timeout=60)


if __name__ == '__main__':
    main()
