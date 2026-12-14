"""Compile the production protected-runtime installer in both payload modes.

Fixtures are inert bytes, never executable programs. ISPP's expanded output
checks the real source mappings and compiled hashes; successful ISCC compilation
also checks the actual installer syntax. Windows package CI requires the
compiler explicitly. These tests do not install anything or exercise services.
"""
from __future__ import annotations

import argparse
from dataclasses import dataclass
import fnmatch
import hashlib
import os
from pathlib import Path, PureWindowsPath
import random
import re
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
PACKAGE = ROOT / "tools/package"
VERSION = "0.9.1"
BROKER_DIRECTORY = r"{commonpf}\Gesher Raw USB Broker"
RUNTIME_DIRECTORY = BROKER_DIRECTORY + r"\runtime"
LARGE_FIXTURE_BYTES = 2 * 1024 * 1024


def find_iscc() -> Path | None:
    configured = os.environ.get("GESHER_ISCC")
    if configured:
        return Path(configured)
    found = shutil.which("ISCC.exe") or shutil.which("iscc")
    if found:
        return Path(found)
    program_files = os.environ.get("ProgramFiles(x86)")
    if program_files:
        candidate = Path(program_files) / "Inno Setup 6/ISCC.exe"
        if candidate.is_file():
            return candidate
    return None


ISCC = find_iscc()


@dataclass(frozen=True)
class RuntimeInput:
    origin: str
    relative: PureWindowsPath
    subdirectory: str

    @property
    def target(self) -> str:
        return RUNTIME_DIRECTORY + self.subdirectory + "\\" + self.relative.name


def runtime_inputs() -> list[RuntimeInput]:
    result = []
    for line in (PACKAGE / "usb-broker-runtime-files.iss").read_text(encoding="utf-8").splitlines():
        if not line.startswith("#emit"):
            continue
        match = re.fullmatch(
            r'#emit EmitRuntimeFile\(AddBackslash\((BuildDir|FilesystemToolsDir|SourcePath)\)'
            r' \+ "([^"]+)", "([^"]*)"\)', line)
        if not match:
            raise AssertionError("Review the new protected runtime allowlist entry: " + line)
        origin, relative, subdirectory = match.groups()
        result.append(RuntimeInput(origin, PureWindowsPath(relative), subdirectory))
    if not result:
        raise AssertionError("The production protected runtime allowlist is empty")
    return result


def file_entries(script: str) -> list[dict[str, str]]:
    result = []
    in_files = False
    for line in script.splitlines():
        section = re.fullmatch(r"\[([^]]+)\]", line.strip())
        if section:
            in_files = section[1].lower() == "files"
            continue
        if not in_files or not line.startswith("Source:"):
            continue
        fields = {}
        for part in line.split(";"):
            name, value = part.strip().split(":", 1)
            value = value.strip()
            if value.startswith('"') and value.endswith('"'):
                value = value[1:-1].replace('""', '"')
            fields[name.lower()] = value
        result.append(fields)
    return result


def ordinary_destination(entry: RuntimeInput) -> str:
    """Use the ordinary Files manifest as an independent mapping oracle."""
    matches = []
    for fields in file_entries((PACKAGE / "gesher.iss").read_text(encoding="utf-8")):
        if fields.get("languages", "en") != "en" or not fields.get("destdir", "").startswith("{app}"):
            continue
        source = fields["source"]
        origin = "BuildDir" if source.startswith("{#BuildDir}\\") else "SourcePath"
        if origin != entry.origin:
            continue
        pattern = PureWindowsPath(source[len("{#BuildDir}\\"):] if origin == "BuildDir" else source)
        try:
            relative = entry.relative.relative_to(pattern.parent)
        except ValueError:
            continue
        recursive = "recursesubdirs" in fields.get("flags", "").split()
        if not recursive and len(relative.parts) != 1:
            continue
        if not fnmatch.fnmatchcase(relative.name, pattern.name):
            continue
        name = fields.get("destname") or (str(relative) if recursive else relative.name)
        directory = fields["destdir"][len("{app}"):].lstrip("\\")
        matches.append(str(PureWindowsPath(directory) / name))
    if len(matches) != 1:
        raise AssertionError(f"Expected exactly one ordinary payload source for {entry}: {matches}")
    return matches[0]


class Fixture:
    def __init__(self, root: Path):
        self.root = root
        self.package = root / "package"
        shutil.copytree(PACKAGE, self.package)
        self.roots = {
            "BuildDir": root / "build [literal inputs]",
            "FilesystemToolsDir": root / "filesystem tools [literal inputs]",
            "SourcePath": self.package,
        }
        self.inputs = runtime_inputs()
        for entry in self.inputs:
            path = self.source(entry)
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(f"inert package fixture: {entry.origin}/{entry.relative}\n".encode())
        # An incompressible shared input makes a hidden second copy measurable.
        (self.roots["BuildDir"] / "dalvikvm.exe").write_bytes(
            random.Random(8195).randbytes(LARGE_FIXTURE_BYTES))
        self.broker = self.roots["BuildDir"] / "gesher-usb-authority.exe"
        self.broker.write_bytes(b"inert authority fixture; never execute\n")

    def source(self, entry: RuntimeInput) -> Path:
        return self.roots[entry.origin].joinpath(*entry.relative.parts)

    def digest(self, entry: RuntimeInput) -> str:
        return hashlib.sha256(self.source(entry).read_bytes()).hexdigest()

    def compile(self, shared: bool) -> tuple[subprocess.CompletedProcess, Path, Path]:
        mode = "shared" if shared else "standalone"
        output = self.root / ("output " + mode)
        output.mkdir()
        expanded = self.root / (mode + ".expanded.iss")
        wrapper = self.package / ("fixture_" + mode + ".iss")
        # SourcePath is the wrapper directory, so keep it beside the copied
        # production scripts/resources. Saving does not bypass compilation.
        wrapper.write_text(
            '#preproc ispp\n#include "gesher-usb-broker.iss"\n'
            f'#expr SaveToFile("{expanded}")\n', encoding="utf-8")
        command = [str(ISCC), "/Qp", "/DBuildDir=" + str(self.roots["BuildDir"]),
                   "/DFilesystemToolsDir=" + str(self.roots["FilesystemToolsDir"]),
                   "/DAppVersion=" + VERSION, "/O" + str(output)]
        if shared:
            command.append("/DSharedRuntimePayload")
        command.append(str(wrapper))
        result = subprocess.run(command, cwd=self.package, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True, errors="replace", timeout=90)
        return result, output / f"gesher-usb-broker-setup-{VERSION}.exe", expanded


def keyed_entries(script: str) -> dict[str, dict[str, str]]:
    result = {}
    for fields in file_entries(script):
        target = fields["destdir"] + "\\" + fields.get("destname", PureWindowsPath(fields["source"]).name)
        if target in result:
            raise AssertionError("Duplicate compiled installer destination: " + target)
        result[target] = fields
    return result


class RuntimeManifestTests(unittest.TestCase):
    def test_every_shared_source_occurs_once_in_the_ordinary_payload(self):
        shared = [entry for entry in runtime_inputs() if entry.origin != "FilesystemToolsDir"]
        self.assertTrue(shared)
        destinations = [ordinary_destination(entry) for entry in shared]
        self.assertEqual(len(destinations), len(set(path.lower() for path in destinations)))


class CompiledRuntimePackageTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if ISCC is None:
            raise unittest.SkipTest("Inno Setup compiler is required for the production compiler checks")
        if not ISCC.is_file():
            raise AssertionError(f"Configured Inno Setup compiler does not exist: {ISCC}")
        temporary = tempfile.TemporaryDirectory(prefix="gesher-shared-package-")
        cls.addClassCleanup(temporary.cleanup)
        cls.fixture = Fixture(Path(temporary.name))
        cls.scripts = {}
        cls.installers = {}
        for shared in (False, True):
            result, installer, expanded = cls.fixture.compile(shared)
            if result.returncode != 0 or not installer.is_file() or not expanded.is_file():
                raise AssertionError(f"Production ISCC compilation failed (shared={shared}):\n{result.stdout}")
            cls.scripts[shared] = expanded.read_text(encoding="utf-8-sig")
            cls.installers[shared] = installer

    def test_standalone_mode_embeds_the_complete_production_allowlist(self):
        files = keyed_entries(self.scripts[False])
        expected = {entry.target for entry in self.fixture.inputs}
        expected.add(BROKER_DIRECTORY + "\\" + self.fixture.broker.name)
        self.assertEqual(set(files), expected)
        for entry in self.fixture.inputs:
            with self.subTest(source=str(entry.relative)):
                compiled = files[entry.target]
                self.assertEqual(compiled["source"], str(self.fixture.source(entry)))
                self.assertEqual(set(compiled["flags"].split()), {"ignoreversion"})

    def test_shared_mode_has_exact_sources_hashes_and_unchanged_destinations(self):
        standalone = keyed_entries(self.scripts[False])
        shared = keyed_entries(self.scripts[True])
        self.assertEqual(set(shared), set(standalone))
        broker = BROKER_DIRECTORY + "\\" + self.fixture.broker.name
        self.assertEqual(shared[broker], standalone[broker])
        for entry in self.fixture.inputs:
            with self.subTest(source=str(entry.relative)):
                compiled = shared[entry.target]
                if entry.origin == "FilesystemToolsDir":
                    self.assertEqual(compiled, standalone[entry.target])
                else:
                    self.assertEqual(compiled["source"], "{src}\\" + ordinary_destination(entry))
                    self.assertEqual(set(compiled["flags"].split()), {"external", "ignoreversion"})
                    self.assertEqual(compiled["hash"].lower(), self.fixture.digest(entry))

    def test_both_modes_verify_every_installed_file_again(self):
        expected = {entry.subdirectory + "\\" + entry.relative.name: self.fixture.digest(entry)
                    for entry in self.fixture.inputs}
        for mode, script in self.scripts.items():
            with self.subTest(shared=mode):
                checks = re.findall(r"ProtectedRuntimeFile\(Root, '([^']+)', '([0-9a-fA-F]{64})'\)", script)
                self.assertEqual(len(checks), len(expected))
                self.assertEqual({path: digest.lower() for path, digest in checks}, expected)

    def test_shared_mode_does_not_embed_the_large_shared_fixture(self):
        saved = self.installers[False].stat().st_size - self.installers[True].stat().st_size
        self.assertGreater(saved, LARGE_FIXTURE_BYTES // 2,
                           "The shared installer still appears to embed the shared runtime payload")

    def test_missing_shared_input_prevents_either_installer_from_compiling(self):
        for shared in (False, True):
            with self.subTest(shared=shared), tempfile.TemporaryDirectory(prefix="gesher-missing-input-") as folder:
                fixture = Fixture(Path(folder))
                (fixture.roots["BuildDir"] / "framework.jar").unlink()
                result, installer, _ = fixture.compile(shared)
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertFalse(installer.exists(), "An incomplete runtime produced a setup executable")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--require-iscc", action="store_true")
    options, remaining = parser.parse_known_args()
    if options.require_iscc and (ISCC is None or not ISCC.is_file()):
        parser.error("Inno Setup is required; set GESHER_ISCC to the installed ISCC.exe")
    unittest.main(argv=[sys.argv[0], *remaining])
