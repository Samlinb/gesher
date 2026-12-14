#!/usr/bin/env python3
# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
"""Execute the actual transfer inventory helper on Windows PowerShell 7 filesystems."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
HELPER = ROOT / "tests/windows/helpers/PortableTransferInventory.ps1"
PACKAGE = "com.gesher.portablefixture"
RETIRED = PACKAGE + ".gesher-old-" + "0123456789abcdef" * 2 + "-1"
PARENTS = ("data", "user_de/0")
POWERSHELL = None

INVOKE = r"""
param([string] $HelperPath, [string] $DataDirectory,
      [switch] $AfterIsolationTransition, [string] $ExpectedPath)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
. $HelperPath
$arguments = @{ DataDirectory=$DataDirectory; AfterIsolationTransition=$AfterIsolationTransition.IsPresent }
if ($ExpectedPath) {
    $arguments.ExpectedDirectories = Get-Content -LiteralPath $ExpectedPath -Raw | ConvertFrom-Json -NoEnumerate
}
$observed = @(Get-PortableTransferInventory @arguments)
ConvertTo-Json -InputObject $observed -Compress
"""


class PortableTransferInventoryTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="gesher-transfer-inventory-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.data = self.root / "private-data"
        self.script = self.root / "inspect.ps1"
        self.script.write_text(INVOKE, encoding="utf-8")
        self.reset()

    def reset(self):
        if self.data.exists():
            shutil.rmtree(self.data)
        for parent in PARENTS:
            current = self.data / parent / PACKAGE
            current.mkdir(parents=True)
            # Real userdata is allowed only inside the one current fixture.
            (current / "fixture-data.txt").write_text("synthetic current data", encoding="utf-8")

    def skeleton(self, name=RETIRED):
        for parent in PARENTS:
            retired = self.data / parent / name
            (retired / "cache" / "empty-child").mkdir(parents=True)
            (retired / "files").mkdir()

    def inspect(self, retired=False, expected=None, success=True):
        arguments = [POWERSHELL, "-NoLogo", "-NoProfile", "-NonInteractive", "-File",
                     str(self.script), "-HelperPath", str(HELPER), "-DataDirectory", str(self.data)]
        if retired:
            arguments.append("-AfterIsolationTransition")
        if expected is not None:
            receipt = self.root / "expected.json"
            receipt.write_text(json.dumps(expected), encoding="utf-8")
            arguments += ["-ExpectedPath", str(receipt)]
        result = subprocess.run(arguments, capture_output=True, text=True, encoding="utf-8",
                                errors="replace", timeout=60)
        details = result.stdout + result.stderr
        if not success:
            self.assertNotEqual(result.returncode, 0, details)
            self.assertIn("Refusing transfer:", details)
            return details
        self.assertEqual(result.returncode, 0, details)
        observed = json.loads(result.stdout)
        self.assertIsInstance(observed, list)
        return observed

    def filesystem(self, operation, path, target=None):
        script = self.root / "filesystem.ps1"
        script.write_text(
            "param([string] $Path, [string] $Target)\n"
            "$ErrorActionPreference = 'Stop'\nSet-StrictMode -Version Latest\n" + operation,
            encoding="utf-8")
        arguments = [POWERSHELL, "-NoLogo", "-NoProfile", "-NonInteractive", "-File",
                     str(script), "-Path", str(path)]
        if target is not None:
            arguments += ["-Target", str(target)]
        result = subprocess.run(arguments, capture_output=True, text=True, encoding="utf-8",
                                errors="replace", timeout=60)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_initial_profile_requires_only_the_current_fixture(self):
        self.assertEqual(self.inspect(), [])
        self.skeleton()
        self.inspect(success=False)

    def test_initial_de_parent_user_or_package_may_be_absent(self):
        for relative in ("user_de", "user_de/0", "user_de/0/" + PACKAGE):
            with self.subTest(relative=relative):
                self.reset()
                shutil.rmtree(self.data / relative)
                self.assertEqual(self.inspect(), [])
                self.inspect(retired=True, success=False)

    def test_initial_de_rejects_foreign_package_and_user(self):
        for relative in ("user_de/0/com.other.app", "user_de/1"):
            with self.subTest(relative=relative):
                self.reset()
                (self.data / relative).mkdir()
                self.inspect(success=False)

    def test_retired_skeleton_records_roots_and_all_nested_directories(self):
        self.skeleton()
        expected = sorted(
            f"{parent}/{RETIRED}{suffix}"
            for parent in PARENTS
            for suffix in ("", "/cache", "/cache/empty-child", "/files"))
        self.assertEqual(self.inspect(retired=True), expected)
        self.assertEqual(self.inspect(retired=True, expected=expected), expected)

    def test_foreign_package_and_extra_root_are_rejected(self):
        for parent in PARENTS:
            for name in ("com.other.app", PACKAGE + ".unexpected"):
                with self.subTest(parent=parent, name=name):
                    self.reset()
                    self.skeleton()
                    (self.data / parent / name).mkdir()
                    self.inspect(retired=True, success=False)

    def test_current_fixture_name_is_case_sensitive(self):
        self.skeleton()
        current = self.data / "data" / PACKAGE
        temporary = current.with_name("renaming-current")
        current.rename(temporary)
        temporary.rename(current.with_name(PACKAGE.upper()))
        self.inspect(retired=True, success=False)

    def test_retired_name_and_generation_must_be_exact(self):
        for name in (
            PACKAGE + ".gesher-old-" + "a" * 31 + "-1",
            PACKAGE + ".gesher-old-" + "A" * 32 + "-1",
            PACKAGE + ".gesher-old-" + "g" * 32 + "-1",
            RETIRED[:-1] + "0",
            RETIRED[:-1] + "2",
            RETIRED[:-1] + "01",
            RETIRED + ".extra",
            "com.other.app" + RETIRED[len(PACKAGE):],
        ):
            with self.subTest(name=name):
                self.reset()
                self.skeleton(name)
                self.inspect(retired=True, success=False)

    def test_ce_and_de_require_the_same_retired_leaf(self):
        self.skeleton()
        old = self.data / "user_de/0" / RETIRED
        old.rename(old.with_name(PACKAGE + ".gesher-old-" + "f" * 32 + "-1"))
        self.inspect(retired=True, success=False)

    def test_retired_roots_cannot_be_missing(self):
        for parent in PARENTS:
            with self.subTest(parent=parent):
                self.reset()
                self.skeleton()
                shutil.rmtree(self.data / parent / RETIRED)
                self.inspect(retired=True, success=False)

    def test_files_are_rejected_even_when_empty_hidden_or_nested(self):
        for relative in ("data/" + RETIRED + "/file",
                         "user_de/0/" + RETIRED + "/cache/empty-child/file"):
            for hidden in (False, True):
                with self.subTest(relative=relative, hidden=hidden):
                    self.reset()
                    self.skeleton()
                    file = self.data / relative
                    file.write_bytes(b"")
                    if hidden:
                        self.filesystem(
                            "$file = Get-Item -LiteralPath $Path -Force\n"
                            "$file.Attributes = $file.Attributes -bor [IO.FileAttributes]::Hidden\n",
                            file)
                    self.inspect(retired=True, success=False)

    def test_file_at_package_parent_is_not_ignored(self):
        self.skeleton()
        (self.data / "data" / "unexpected-file").write_bytes(b"")
        self.inspect(retired=True, success=False)

    def test_directory_streams_are_rejected_at_root_and_descendant(self):
        for relative in ("data/" + RETIRED,
                         "user_de/0/" + RETIRED + "/cache/empty-child"):
            with self.subTest(relative=relative):
                self.reset()
                self.skeleton()
                self.filesystem(
                    "Set-Content -LiteralPath $Path -Stream 'unexpected' -Value 'synthetic stream' -NoNewline\n"
                    "if (@(Get-Item -LiteralPath $Path -Stream 'unexpected' -ErrorAction Stop).Count -ne 1) { throw 'Stream fixture was not created.' }\n",
                    self.data / relative)
                self.inspect(retired=True, success=False)

    def test_reparse_points_are_rejected_before_descending(self):
        for relative in ("data/" + RETIRED,
                         "data/" + RETIRED + "/cache/empty-child",
                         "user_de"):
            with self.subTest(relative=relative):
                self.reset()
                self.skeleton()
                link = self.data / relative
                target = self.root / "junction-target"
                if target.exists():
                    shutil.rmtree(target)
                shutil.copytree(link, target)
                sentinel = target / "must-not-be-read.txt"
                sentinel.write_text("synthetic external sentinel", encoding="utf-8")
                shutil.rmtree(link)
                self.filesystem(
                    "$null = New-Item -ItemType Junction -Path $Path -Target $Target\n"
                    "if (((Get-Item -LiteralPath $Path -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) -eq 0) { throw 'Junction fixture was not created.' }\n",
                    link, target)
                details = self.inspect(retired=True, success=False)
                self.assertIn("reparse point", details)
                self.assertEqual(sentinel.read_text(encoding="utf-8"), "synthetic external sentinel")

    def test_target_rejects_extra_or_missing_nested_directory(self):
        for extra in (False, True):
            with self.subTest(extra=extra):
                self.reset()
                self.skeleton()
                expected = self.inspect(retired=True)
                leaf = self.data / "data" / RETIRED / "cache" / "empty-child"
                if extra:
                    (leaf / "extra").mkdir()
                else:
                    leaf.rmdir()
                self.inspect(retired=True, expected=expected, success=False)

    def test_target_rejects_another_well_formed_retired_generation(self):
        self.skeleton()
        expected = self.inspect(retired=True)
        for parent in PARENTS:
            old = self.data / parent / RETIRED
            old.rename(old.with_name(PACKAGE + ".gesher-old-" + "f" * 32 + "-1"))
        self.inspect(retired=True, expected=expected, success=False)

    def test_target_receipt_must_match_exact_paths_and_order(self):
        self.skeleton()
        expected = self.inspect(retired=True)
        altered = (
            [],
            expected[:-1],
            expected + [expected[-1]],
            list(reversed(expected)),
            [expected[0].upper()] + expected[1:],
        )
        for receipt in altered:
            with self.subTest(receipt=receipt):
                self.inspect(retired=True, expected=receipt, success=False)

    def test_source_receipt_cannot_be_applied_before_transition(self):
        self.inspect(expected=[], success=False)


def main():
    global POWERSHELL
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--powershell", help="Windows PowerShell 7 executable; defaults to pwsh on PATH")
    options, remaining = parser.parse_known_args()
    POWERSHELL = shutil.which(options.powershell or "pwsh")
    missing = "Windows with PowerShell 7.2 or newer is required for actual ADS and junction tests."
    if os.name != "nt" or not POWERSHELL:
        if any(os.environ.get(name, "").lower() == "true" for name in ("CI", "GITHUB_ACTIONS")):
            parser.error(missing + " CI must not skip this contract.")
        print("SKIP: " + missing)
        return 0
    version = subprocess.run(
        [POWERSHELL, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command",
         "if (-not $IsWindows -or $PSVersionTable.PSVersion -lt [version]'7.2') { throw 'Windows PowerShell 7.2 or newer is required.' }; $PSVersionTable.PSVersion.ToString()"],
        capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=60)
    if version.returncode:
        parser.error(version.stdout + version.stderr)
    print("Actual Windows PowerShell inventory contract: " + version.stdout.strip(), flush=True)
    unittest.main(argv=[sys.argv[0], *remaining], verbosity=2)
    return 0


if __name__ == "__main__":
    sys.exit(main())
