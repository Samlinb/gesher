#!/usr/bin/env python3
"""Run actual task-removal service cleanup (onTaskRemoved, stopWithTask) on a JVM."""
from __future__ import annotations
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
# The task service removes a task; the activity manager hands it to ActiveServices.
SERVER = ("ActiveServices.java", "ActivityManagerService.java", "ActivityTaskManagerService.java")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("framework-classes", "core-classes", "app-classes", "apksig", "java-home"):
        parser.add_argument("--" + name, required=True, type=Path)
    parser.add_argument("--source-ref", help="Compile prior task and service managers as a regression control")
    args = parser.parse_args()
    cc = shutil.which("cc")
    if not cc:
        parser.error("A C compiler is required for native initialization boundaries")
    classpath = os.pathsep.join(str(path.resolve()) for path in
            (args.app_classes, args.framework_classes, args.core_classes, args.apksig))
    with tempfile.TemporaryDirectory(prefix="gesher-task-removed-services-") as directory:
        work = Path(directory); classes = work / "classes"; classes.mkdir()
        library = work / "libtask_removed_services_host.so"
        subprocess.run([cc, "-std=c11", "-D_POSIX_C_SOURCE=200809L", "-shared", "-fPIC",
                        "-I" + str(args.java_home / "include"), "-I" + str(args.java_home / "include/linux"),
                        str(ROOT / "tests/activity-finish/framework_host.c"), "-o", str(library)], check=True)
        server = [ROOT / "app/java/com/gesher/server" / name for name in SERVER]
        if args.source_ref:
            prior = work / "prior"; prior.mkdir()
            server = []
            for name in SERVER:
                relative = "app/java/com/gesher/server/" + name
                source = prior / name
                source.write_bytes(subprocess.run(["git", "show", args.source_ref + ":" + relative],
                        cwd=ROOT, check=True, capture_output=True).stdout)
                server.append(source)
        sources = [*server, ROOT / "tests/dex-services/gesher/services/TaskRemovedServicesContractTest.java",
                   ROOT / "tests/activity-finish/TaskRemovedServicesHost.java"]
        subprocess.run([str(args.java_home / "bin/javac"), "-encoding", "UTF-8", "-cp", classpath,
                        "-d", str(classes), *(str(path) for path in sources)], check=True)
        cleaner = work / "cleaner" / "sun" / "misc"; cleaner.mkdir(parents=True)
        cleaner_inputs = list((args.core_classes / "sun/misc").glob("Cleaner*.class"))
        if not cleaner_inputs:
            raise ValueError("Android core compile input has no Cleaner classes")
        for entry in cleaner_inputs:
            shutil.copy2(entry, cleaner / entry.name)
        env = os.environ.copy(); env["ANDROID_DATA"] = str(work / "data")
        env["GESHER_MICROG_SPOOF"] = "1"
        subprocess.run([str(args.java_home / "bin/java"), "-XX:-UsePerfData",
                        "--patch-module", "jdk.unsupported=" + str(work / "cleaner"),
                        "-cp", str(classes) + os.pathsep + classpath,
                        "TaskRemovedServicesHost", str(library)], env=env, check=True, timeout=90)


if __name__ == "__main__":
    main()
