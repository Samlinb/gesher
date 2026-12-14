#!/usr/bin/env python3
"""Exercise production mincore, mapping coverage and bounded residency queries.

Only the native VirtualQuery/QueryWorkingSetEx transport is a fixture. This is
not a Windows working-set integration test.
"""
import argparse
import hashlib
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent


def section(source, first, following):
    if source.count(first) != 1 or source.count(following) != 1:
        raise ValueError("ambiguous production section: " + first)
    return source[source.index(first):source.index(following, source.index(first))]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    mapper = (ROOT / "compat/posix/src/mman.cc").read_text()
    shim = (ROOT / "compat/bionic/extra_sys_bionic.cc").read_text()
    implementation = "\n".join((
        section(mapper, "size_t RoundUp(", "// Validate before rounding or forming a range end."),
        section(mapper, "std::map<uintptr_t, Region>::iterator FindRegion(",
                "\nstd::map<uintptr_t, Region>::iterator AddRegion("),
        section(mapper, "template <typename Fn>\nbool ForEachWorkingSetBatch(",
                "// Only pass runs known to be locked."),
        section(mapper, "bool IsMappedRange(", "// The native allocator can retire"),
        section(mapper, "int mincore(", "\nint mlock("),
        section(shim, "int BIONIC_SYSV Mincore(", "\nint BIONIC_SYSV PosixMadvise("),
    ))
    template = (ROOT / "tests/mman/mincore_host_test.cc.in").read_text()
    if template.count("@PRODUCTION_MINCORE@") != 1:
        raise ValueError("ambiguous mincore template marker")
    print("Production mincore sections SHA256 " + hashlib.sha256(implementation.encode()).hexdigest(), flush=True)
    with tempfile.TemporaryDirectory(prefix="gesher-mincore-") as temporary:
        folder = Path(temporary)
        generated = folder / "mincore_test.cc"
        executable = folder / "mincore_test"
        generated.write_text(template.replace("@PRODUCTION_MINCORE@", implementation))
        command = shlex.split(args.cxx) + ["-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-pthread", str(generated), "-o", str(executable)]
        if args.sanitize:
            command += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
        subprocess.run(command, check=True, timeout=120)
        return subprocess.run([str(executable)], cwd=folder, timeout=30).returncode


if __name__ == "__main__":
    raise SystemExit(main())
