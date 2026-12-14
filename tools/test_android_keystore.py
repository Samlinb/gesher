#!/usr/bin/env python3
# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
"""Run the AndroidKeyStore provider contracts on a JVM with the platform JCA providers.

The production provider classes come from the freshly built app classes. The keys to
import come from keytool. Two writer processes share one store file to exercise the
process-shared lock. No Android Keystore service, hardware, ART or Windows execution is
claimed by this host run.
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
from test_keystore_fallback import build_crypto_library

ROOT = Path(__file__).resolve().parents[1]


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("java-home", "framework-classes", "core-classes", "app-classes"):
        parser.add_argument("--" + name, required=True, type=Path)
    parser.add_argument("--apksig", type=Path, help="Accepted with the other framework contract arguments")
    args = parser.parse_args()
    cc = shutil.which("cc")
    if not cc:
        parser.error("A C compiler is required for the host native boundaries")
    classpath = os.pathsep.join(str(path.resolve()) for path in
                                (args.app_classes, args.framework_classes, args.core_classes))
    java = args.java_home / "bin/java"
    with tempfile.TemporaryDirectory(prefix="gesher-android-keystore-") as directory:
        work = Path(directory)
        build_crypto_library(args.java_home, work)
        classes = work / "classes"
        classes.mkdir()
        library = work / "libandroid_keystore_host.so"
        subprocess.run([cc, "-std=c11", "-D_POSIX_C_SOURCE=200809L", "-shared", "-fPIC",
                        "-I" + str(args.java_home / "include"), "-I" + str(args.java_home / "include/linux"),
                        str(ROOT / "tests/component-caller/framework_host.c"), "-o", str(library)], check=True)
        subprocess.run([str(args.java_home / "bin/javac"), "-encoding", "UTF-8", "-cp", classpath,
                        "-d", str(classes),
                        str(ROOT / "tests/keystore/com/gesher/app/AndroidKeyStoreContractTest.java"),
                        str(ROOT / "tests/biometrics/keystore/ProtectionFixture.java")], check=True)
        keys = work / "imports.p12"
        for alias, algorithm in (("rsa", ["-keyalg", "RSA", "-keysize", "2048"]),
                                 ("ec", ["-keyalg", "EC", "-groupname", "secp256r1"]),
                                 ("dsa", ["-keyalg", "DSA", "-keysize", "2048"])):
            subprocess.run([str(args.java_home / "bin/keytool"), "-genkeypair", "-keystore", str(keys),
                            "-storetype", "PKCS12", "-storepass", "android", "-keypass", "android",
                            "-alias", alias, *algorithm, "-dname", "CN=Gesher keystore contract",
                            "-validity", "2"], check=True, timeout=60)
        run_classpath = str(classes) + os.pathsep + classpath
        env = os.environ.copy()
        env["ANDROID_DATA"] = str(work / "data")

        def jvm(*arguments: str) -> list[str]:
            return [str(java), "-XX:-UsePerfData", "-cp", run_classpath,
                    "com.gesher.app.AndroidKeyStoreContractTest", str(library), *arguments]

        contracts = work / "contracts"
        contracts.mkdir()
        subprocess.run(jvm("contracts", str(contracts), str(keys)), env=env, check=True, timeout=180)

        shared = work / "shared"
        shared.mkdir()
        store = shared / ".gesher-keystore"
        count = "25"
        writers = [subprocess.Popen(jvm("writer", str(store), prefix, count), env=env)
                   for prefix in ("first-", "second-")]
        for writer in writers:
            if writer.wait(timeout=180) != 0:
                raise SystemExit("A concurrent AndroidKeyStore writer failed")
        subprocess.run(jvm("verify", str(store), count, "first-", "second-"), env=env, check=True, timeout=60)


if __name__ == "__main__":
    main()
