# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
"""Isolated packaging controls; generated ELF headers are not runtime fixtures."""
import hashlib
import json
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch
import zipfile

from package_native_assets import ASSETS, derive, digest


class NativeAssetsTest(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.apk = self.root / "supplier.apk"
        self.x86 = self.root / "x86.so"
        self.arm = self.root / "arm.so"
        self.output = self.root / "derived.apk"
        self.evidence = self.root / "evidence.json"
        with zipfile.ZipFile(self.apk, "w") as target:
            target.writestr("AndroidManifest.xml", b"isolated packaging manifest")
            target.writestr("classes.dex", b"isolated packaging dex")
        for path, machine in ((self.x86, 62), (self.arm, 183)):
            header = bytearray(64)
            header[:7] = b"\x7fELF\x02\x01\x01"
            struct.pack_into("<HH", header, 16, 3, machine)
            path.write_bytes(header)

    def package(self):
        return derive(self.apk, self.x86, self.arm, self.output, self.evidence)

    def test_original_inputs_members_and_offsets_remain_unchanged(self):
        before = {path: path.read_bytes() for path in (self.apk, self.x86, self.arm)}
        result = self.package()
        self.assertEqual(before, {path: path.read_bytes() for path in before})
        self.assertEqual(result, json.loads(self.evidence.read_text()))
        self.assertEqual(result["output"]["sha256"], digest(self.output))
        self.assertEqual(result["input_apk_members"], result["output_apk_members"][:2])
        with zipfile.ZipFile(self.output) as apk:
            self.assertEqual(apk.read(ASSETS["x86_64"]), self.x86.read_bytes())
            self.assertEqual(apk.read(ASSETS["arm64-v8a"]), self.arm.read_bytes())
            for row in result["output_apk_members"]:
                self.assertEqual(row["sha256"], hashlib.sha256(apk.read(row["name"])).hexdigest())

    def test_swapped_abi_is_rejected_without_publishing(self):
        with self.assertRaises(ValueError):
            derive(self.apk, self.arm, self.x86, self.output, self.evidence)
        self.assertFalse(self.output.exists())
        self.assertFalse(self.evidence.exists())

    def test_existing_output_is_not_overwritten(self):
        self.output.write_bytes(b"existing")
        with self.assertRaises(ValueError):
            self.package()
        self.assertEqual(self.output.read_bytes(), b"existing")

    def test_supplier_path_cannot_be_output(self):
        original = self.apk.read_bytes()
        with self.assertRaises(ValueError):
            derive(self.apk, self.x86, self.arm, self.apk, self.evidence)
        self.assertEqual(self.apk.read_bytes(), original)

    def test_concurrent_output_is_never_replaced(self):
        import os
        link = os.link

        def publish(source, target):
            self.output.write_bytes(b"concurrent sentinel")
            return link(source, target)

        with patch("package_native_assets.os.link", side_effect=publish):
            with self.assertRaises(FileExistsError):
                self.package()
        self.assertEqual(self.output.read_bytes(), b"concurrent sentinel")
        self.assertEqual(json.loads(self.evidence.read_text())["publication"], "failed")

    def test_signed_apk_is_rejected(self):
        with zipfile.ZipFile(self.apk, "a") as target:
            target.writestr("META-INF/CERT.RSA", b"isolated signing marker")
        with self.assertRaises(ValueError):
            self.package()
        self.assertFalse(self.output.exists())

    def test_existing_asset_cannot_be_replaced(self):
        with zipfile.ZipFile(self.apk, "a") as target:
            target.writestr(ASSETS["x86_64"], b"existing")
        with self.assertRaises(ValueError):
            self.package()
        self.assertFalse(self.output.exists())


if __name__ == "__main__":
    unittest.main()
