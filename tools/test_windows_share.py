#!/usr/bin/env python3
"""Run the Windows Share temporary-file contracts (docs/windows-share.md).

The production WindowsShareFiles copies, bounds, abandons and removes real host
files; only the streams are fixtures. It is plain Java, so this runs on any JDK.
The chooser semantics are in ChooserContractTest (tools/test_intent_chooser.py) and
the native DataPackage path in tests/share/share_windows_test.cc.
"""
from __future__ import annotations

import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--java-home", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="gesher-windows-share-") as temporary:
        classes = Path(temporary) / "classes"
        classes.mkdir()
        subprocess.run([str(args.java_home / "bin" / "javac"), "-encoding", "UTF-8", "-Xlint:all", "-Werror",
                        "-d", str(classes),
                        str(ROOT / "app/java/com/gesher/server/WindowsShareFiles.java"),
                        str(ROOT / "app/java/com/gesher/server/WindowsShareWork.java"),
                        str(ROOT / "tests/windows-share/WindowsShareWorkTest.java"),
                        str(ROOT / "tests/windows-share/WindowsShareFilesTest.java")], check=True)
        subprocess.run([str(args.java_home / "bin" / "java"), "-cp", str(classes),
                        "com.gesher.server.WindowsShareFilesTest"], check=True, timeout=120)
        subprocess.run([str(args.java_home / "bin" / "java"), "-cp", str(classes),
                        "com.gesher.server.WindowsShareWorkTest"], check=True, timeout=30)


if __name__ == "__main__":
    main()
