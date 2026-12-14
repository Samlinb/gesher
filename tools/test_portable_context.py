#!/usr/bin/env python3
# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
"""Exercise production Windows consent IDs across independent JVM contexts."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--java-home", required=True, type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="gesher-portable-context-") as folder:
        subprocess.run([str(args.java_home / "bin/javac"), "-encoding", "UTF-8", "-d", folder,
                        str(ROOT / "app/java/com/gesher/server/PortableContext.java"),
                        str(ROOT / "tests/package/PortableContextHost.java")], check=True)
        for mode in ("ordinary", "initial", "imported", "invalid"):
            env = os.environ.copy()
            env.pop("GESHER_PORTABLE_CONTEXT", None)
            env.pop("GESHER_PORTABLE_LEGACY_CONTEXT", None)
            if mode != "ordinary":
                env["GESHER_PORTABLE_CONTEXT"] = "0123456789abcdef0123456789abcdef" if mode != "invalid" else "broken"
                env["GESHER_PORTABLE_LEGACY_CONTEXT"] = "1" if mode == "initial" else "0"
            subprocess.run([str(args.java_home / "bin/java"), "-cp", folder,
                            "com.gesher.server.PortableContextHost", mode], env=env, check=True, timeout=30)


if __name__ == "__main__":
    main()
