#!/usr/bin/env python3
"""Camera frame rates through the protected camera broker (gesher-runtime/gesher#785).

Builds tests/devices/camera_broker: the unchanged guest and host halves of
compat/devices/brokered_camera.cc over a real pipe (a socketpair behind the test's
posix_win32/windows.h stand-in here, a named pipe on Windows), with Media Foundation
replaced by devices and captures whose rates the test sets. No physical camera, Media
Foundation or AppContainer is involved.

--source-ref REV builds the production files from REV instead of the worktree (the
test files always come from the worktree), so `--source-ref upstream/main` is the
negative control: it must fail.
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TEST_DIR = "tests/devices/camera_broker"
PRODUCTION = [
    "compat/devices/brokered_camera.cc",
    "compat/devices/brokered_camera.h",
    "compat/devices/camera_mf.h",
    "compat/devices/camera_trace.h",
    "compat/posix/include/gesher/capture_policy.h",
]
SOURCES = ["camera_broker_rates_test.cc", "guest_side.cc", "host_side.cc"]


def production_text(path: str, source_ref: str | None) -> str:
    if source_ref is None:
        return (ROOT / path).read_text()
    return subprocess.run(["git", "show", f"{source_ref}:{path}"], cwd=ROOT, check=True,
                          capture_output=True, text=True).stdout


def stage(tree: Path, source_ref: str | None) -> None:
    for path in PRODUCTION:
        target = tree / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(production_text(path, source_ref))
    for source in sorted((ROOT / TEST_DIR).rglob("*")):
        if source.is_file():
            target = tree / source.relative_to(ROOT)
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(source.read_bytes())


def compile_command(cxx: str, tree: Path, binary: Path, sanitize: bool) -> list[str]:
    test = tree / TEST_DIR
    command = shlex.split(cxx) + [
        "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-pthread",
        f"-I{test / 'posix_win32'}", f"-I{test / 'standins'}",
    ]
    if sanitize:
        command += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-fno-omit-frame-pointer"]
    return command + [str(test / name) for name in SOURCES] + ["-o", str(binary)]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--source-ref", help="build the production files from this revision")
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    args = parser.parse_args()
    if os.name == "nt":
        parser.error("on Windows, build the test with cl (see .github/workflows/ci.yml)")

    with tempfile.TemporaryDirectory(prefix="gesher-camera-broker-") as temporary:
        tree = Path(temporary)
        stage(tree, args.source_ref)
        binary = tree / "camera_broker_rates_test"
        subprocess.run(compile_command(args.cxx, tree, binary, args.sanitize), check=True,
                       timeout=300)
        result = subprocess.run([str(binary)], check=False, timeout=300)
        return result.returncode


if __name__ == "__main__":
    raise SystemExit(main())
