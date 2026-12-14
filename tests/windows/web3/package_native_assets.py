#!/usr/bin/env python3
# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
"""Derive an unsigned Web3 fixture APK from already accepted supplier inputs.

This does not download or accept suppliers. Call it after receipt/digest validation.
Original APK members retain their offsets and content; only fixture assets are added.
The derived APK and JSON evidence must have distinct, previously absent paths.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import struct
import tempfile
import zipfile

MAX_LIBRARY = 16 * 1024 * 1024
ASSETS = {
    "x86_64": "assets/gesher-web3-native/x86_64/web3_network.so",
    "arm64-v8a": "assets/gesher-web3-native/arm64-v8a/web3_network.so",
}


def digest(path):
    value = hashlib.sha256()
    with path.open("rb") as source:
        for block in iter(lambda: source.read(1024 * 1024), b""):
            value.update(block)
    return value.hexdigest()


def inventory(path):
    with zipfile.ZipFile(path) as apk:
        entries = apk.infolist()
        names = [entry.filename for entry in entries]
        if len(entries) > 8192 or len(set(names)) != len(names):
            raise ValueError("duplicate or excessive APK entries")
        if sum(entry.file_size for entry in entries) > 512 * 1024 * 1024:
            raise ValueError("APK expanded size exceeds bound")
        result = []
        for entry in entries:
            name = PurePosixPath(entry.filename)
            if name.is_absolute() or ".." in name.parts or "\\" in entry.filename:
                raise ValueError("unsafe APK member")
            value = hashlib.sha256()
            with apk.open(entry) as source:
                for block in iter(lambda: source.read(1024 * 1024), b""):
                    value.update(block)
            result.append({"name": entry.filename, "size": entry.file_size,
                           "compressed_size": entry.compress_size,
                           "method": entry.compress_type, "offset": entry.header_offset,
                           "sha256": value.hexdigest()})
        return result


def unsigned_fixture(path):
    with zipfile.ZipFile(path) as apk:
        names = set(apk.namelist())
        if not {"AndroidManifest.xml", "classes.dex"}.issubset(names):
            raise ValueError("input is not the compiled Web3 fixture APK")
        if any(name.upper().startswith("META-INF/") and
               name.upper().endswith((".SF", ".RSA", ".DSA", ".EC")) for name in names):
            raise ValueError("signed APKs cannot be modified by this fixture helper")
        with path.open("rb") as source:
            source.seek(max(0, apk.start_dir - 16))
            if source.read(16) == b"APK Sig Block 42":
                raise ValueError("APK signing block cannot be modified")


def library_bytes(path, machine):
    if not 64 <= path.stat().st_size <= MAX_LIBRARY:
        raise ValueError("native fixture ELF size outside bound")
    with path.open("rb") as source:
        data = source.read(MAX_LIBRARY + 1)
    if len(data) < 64 or len(data) > MAX_LIBRARY:
        raise ValueError("native fixture ELF size changed outside bound")
    if (data[:7] != b"\x7fELF\x02\x01\x01" or
            struct.unpack_from("<HH", data, 16) != (3, machine)):
        raise ValueError("native fixture must be a real ELF64 shared library of the selected ABI")
    return data


def derive(apk, x86, arm64, output, evidence):
    apk, x86, arm64, output, evidence = [Path(item).resolve() for item in
                                       (apk, x86, arm64, output, evidence)]
    if len({apk, x86, arm64, output, evidence}) != 5 or output.exists() or evidence.exists():
        raise ValueError("inputs and new output/evidence paths must be distinct")
    if apk.stat().st_size > 256 * 1024 * 1024:
        raise ValueError("APK size exceeds bound")
    inputs = [{"path": str(path), "size": path.stat().st_size, "sha256": digest(path)}
              for path in (apk, x86, arm64)]
    unsigned_fixture(apk)
    before = inventory(apk)
    if any(row["name"] in ASSETS.values() for row in before):
        raise ValueError("supplier APK already contains native fixture assets")
    payloads = {"x86_64": library_bytes(x86, 62), "arm64-v8a": library_bytes(arm64, 183)}
    for row, data in zip(inputs[1:], payloads.values()):
        if hashlib.sha256(data).hexdigest() != row["sha256"]:
            raise ValueError("native supplier input changed while reading")
    output.parent.mkdir(parents=True, exist_ok=True)
    evidence.parent.mkdir(parents=True, exist_ok=True)
    descriptor, temporary = tempfile.mkstemp(prefix=".web3-assets-", suffix=".apk", dir=output.parent)
    os.close(descriptor)
    temporary = Path(temporary)
    try:
        shutil.copyfile(apk, temporary)
        with zipfile.ZipFile(temporary, "a") as target:
            for abi, data in payloads.items():
                entry = zipfile.ZipInfo(ASSETS[abi], (1980, 1, 1, 0, 0, 0))
                entry.compress_type = zipfile.ZIP_DEFLATED
                target.writestr(entry, data)
        after = inventory(temporary)
        if after[:len(before)] != before or len(after) != len(before) + 2:
            raise ValueError("original APK member content, metadata or alignment changed")
        for row in inputs:
            if digest(Path(row["path"])) != row["sha256"]:
                raise ValueError("supplier input changed while deriving fixture")
        result = {"schema": 1, "kind": "derived-web3-native-fixture", "publication": "candidate",
                  "scope": "fixture packaging only; upstream supplier acceptance is separate",
                  "inputs": inputs, "input_apk_members": before,
                  "output": {"path": str(output), "size": temporary.stat().st_size,
                             "sha256": digest(temporary)}, "output_apk_members": after}
        # The same-directory hard link publishes atomically without replacing a
        # concurrent output. Never fall back to an overwrite operation.
        with evidence.open("x", encoding="utf-8", newline="\n") as record:
            json.dump(result, record, indent=2, sort_keys=True)
            record.write("\n")
            record.flush()
            try:
                os.link(temporary, output)
                result["publication"] = "published"
            except OSError:
                result["publication"] = "failed"
                raise
            finally:
                record.seek(0)
                record.truncate()
                json.dump(result, record, indent=2, sort_keys=True)
                record.write("\n")
        return result
    finally:
        temporary.unlink(missing_ok=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("apk", "x86", "arm64", "output", "evidence"):
        parser.add_argument("--" + name, required=True, type=Path)
    arguments = parser.parse_args()
    result = derive(arguments.apk, arguments.x86, arguments.arm64, arguments.output, arguments.evidence)
    print(json.dumps({"derived_apk": result["output"], "members": len(result["output_apk_members"])}))


if __name__ == "__main__":
    main()
