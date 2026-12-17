"""Contracts for the test shards' WebView2 warm-up (tools/ci/warm_webview2.ps1).

Every shard that starts WebView2 warms it up once, after the probe is staged
and before its first WebView2 step; the warm-up can only warn, never fail or
pass a test. Pure metadata: no Windows, network or API work.
"""
import copy
import json
from pathlib import Path
import re
import unittest

import yaml

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = "tools/ci/warm_webview2.ps1"
# What starts WebView2 in a track or a step: the runtime helper, a WebView2
# fixture runner, the native probe, or the microG suite with its WebView lifecycle.
STARTS_WEBVIEW2 = re.compile(
    r"webview/Runtime\.ps1|run-webview-[\w-]+\.ps1|run-microg-security\.ps1|webview2_probe")
SHARD_LIST = re.compile(r"^contains\(fromJSON\('(\[[^']*\])'\), matrix\.shard\)$")
ONE_SHARD = re.compile(r"matrix\.shard == '([a-z0-9-]+)'")
WEBVIEW_ARTIFACT = "ci-suppliers/core/artifacts/webview"
# Where the webview artifact (webview2_probe.exe) is staged, and where the warm-up looks.
STAGED_IN = re.compile(r"--source ci-suppliers/core/artifacts/webview\s[^\n]*?--destination\s+(\S+)")
WARMUP_DIR = re.compile(r"\s-Dir\s+['\"]?([^\s'\"]+)")
# The script's top level after its functions: only these may stand outside a
# try (everything else could fail the step).
TOP_LEVEL = re.compile(r"^(try \{|\} catch \{|\} finally \{|\}|exit 0|\$\w+ = (\$true|\$false|\$null|''))$")


def load_workflow():
    return yaml.safe_load((ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8"))


def webview_track_shards():
    manifest = json.loads((ROOT / "tests/windows/test-shards.json").read_text(encoding="utf-8"))
    shards = set()
    for shard, group in manifest.items():
        for track in group["tracks"]:
            text = (ROOT / "tests/windows/tracks" / track).read_text(encoding="utf-8")
            if STARTS_WEBVIEW2.search(text):
                shards.add(shard)
    return shards


def violations(workflow, track_shards):
    steps = workflow["jobs"]["test-shards"]["steps"]
    problems = []
    warmups = [i for i, step in enumerate(steps) if SCRIPT in str(step.get("run", ""))]
    if len(warmups) != 1:
        return [f"expected one warm-up step, found {len(warmups)}"]
    at = warmups[0]
    warmup = steps[at]
    match = SHARD_LIST.match(str(warmup.get("if", "")).strip())
    if not match:
        return ["the warm-up must run for an explicit list of shards"]
    listed = set(json.loads(match.group(1)))

    # Shards whose tracks start WebView2, and shards of steps that start it directly.
    needed = set(track_shards)
    first_use = {}
    for i, step in enumerate(steps):
        run = str(step.get("run", ""))
        if i == at:
            continue
        if "tests/windows/run-tests.ps1" in run:
            for shard in track_shards:
                first_use.setdefault(shard, i)
        elif STARTS_WEBVIEW2.search(run):
            shards = set(ONE_SHARD.findall(str(step.get("if", ""))))
            if not shards:
                problems.append(f"step {step.get('name')!r} starts WebView2 without a shard condition")
            needed |= shards
            for shard in shards:
                first_use[shard] = min(first_use.get(shard, i), i)
    if listed != needed:
        problems.append(f"warm-up shards {sorted(listed)} are not the WebView2 shards {sorted(needed)}")
    for shard, index in sorted(first_use.items()):
        if index < at:
            problems.append(f"{shard}: step {steps[index].get('name')!r} starts WebView2 before the warm-up")

    # The probe it starts must already be staged in dist.
    staged = [i for i, step in enumerate(steps) if WEBVIEW_ARTIFACT in str(step.get("run", ""))]
    if not staged or staged[0] > at:
        problems.append("the warm-up runs before the webview artifact (webview2_probe.exe) is staged")
    else:
        destination = STAGED_IN.search(str(steps[staged[0]].get("run", "")))
        directory = WARMUP_DIR.search(str(warmup.get("run", "")))
        if not destination or not directory or directory.group(1) != destination.group(1):
            problems.append("the warm-up's -Dir is not where the webview artifact (webview2_probe.exe) is staged")

    # Bounded, and never a test result.
    if warmup.get("continue-on-error") is not True:
        problems.append("the warm-up must continue on error")
    timeout = warmup.get("timeout-minutes")
    if not isinstance(timeout, int) or not 1 <= timeout <= 5:
        problems.append("the warm-up needs a timeout of at most 5 minutes")
    if warmup.get("env") or warmup.get("id") or warmup.get("uses"):
        problems.append("the warm-up must not set test environment, outputs or actions")
    for step in steps:
        if "steps." in str(step.get("if", "")) and "warm" in str(step.get("if", "")).lower():
            problems.append(f"step {step.get('name')!r} depends on the warm-up")
    return problems


class WebViewWarmupWorkflow(unittest.TestCase):
    def setUp(self):
        self.workflow = load_workflow()
        self.tracks = webview_track_shards()

    def steps(self, workflow):
        return workflow["jobs"]["test-shards"]["steps"]

    def index(self, workflow, text):
        found = [i for i, step in enumerate(self.steps(workflow)) if text in str(step.get("run", ""))]
        self.assertEqual(len(found), 1, text)
        return found[0]

    def test_actual_workflow(self):
        self.assertEqual(self.tracks, {"windowing", "contracts"})
        self.assertEqual(violations(self.workflow, self.tracks), [])
        run = self.steps(self.workflow)[self.index(self.workflow, SCRIPT)]["run"]
        self.assertEqual(WARMUP_DIR.search(run).group(1), "dist")

    def test_sparse_checkout_has_the_script(self):
        checkout = self.steps(self.workflow)[0]
        self.assertIn("tools/ci", checkout["with"]["sparse-checkout"].split())

    def test_warmup_after_tests_is_rejected(self):
        workflow = copy.deepcopy(self.workflow)
        steps = self.steps(workflow)
        warmup = steps.pop(self.index(workflow, SCRIPT))
        steps.insert(self.index(workflow, "tests/windows/run-tests.ps1") + 1, warmup)
        self.assertTrue(any("before the warm-up" in p for p in violations(workflow, self.tracks)))

    def test_missing_shard_is_rejected(self):
        for shard in ("windowing", "contracts", "compilation"):
            workflow = copy.deepcopy(self.workflow)
            step = self.steps(workflow)[self.index(workflow, SCRIPT)]
            shards = [s for s in ("windowing", "contracts", "compilation") if s != shard]
            step["if"] = "contains(fromJSON('%s'), matrix.shard)" % json.dumps(shards, separators=(",", ":"))
            with self.subTest(shard=shard):
                self.assertTrue(violations(workflow, self.tracks))

    def test_failing_warmup_is_rejected(self):
        for key, value in (("continue-on-error", False), ("timeout-minutes", 30), ("env", {"GESHER_SANDBOX": "x"})):
            workflow = copy.deepcopy(self.workflow)
            self.steps(workflow)[self.index(workflow, SCRIPT)][key] = value
            with self.subTest(key=key):
                self.assertTrue(violations(workflow, self.tracks))

    def test_warmup_looking_elsewhere_for_the_probe_is_rejected(self):
        for replacement in ("-Dir build", "-Dir 'dist/webview'", ""):
            workflow = copy.deepcopy(self.workflow)
            step = self.steps(workflow)[self.index(workflow, SCRIPT)]
            step["run"] = step["run"].replace("-Dir dist", replacement)
            self.assertNotEqual(step["run"], self.steps(self.workflow)[self.index(self.workflow, SCRIPT)]["run"])
            with self.subTest(replacement=replacement):
                self.assertTrue(any("-Dir" in p for p in violations(workflow, self.tracks)))

    def test_warmup_before_the_probe_is_staged_is_rejected(self):
        workflow = copy.deepcopy(self.workflow)
        steps = self.steps(workflow)
        warmup = steps.pop(self.index(workflow, SCRIPT))
        steps.insert(1, warmup)
        self.assertTrue(any("staged" in p for p in violations(workflow, self.tracks)))


class WebViewWarmupScript(unittest.TestCase):
    def setUp(self):
        self.text = (ROOT / SCRIPT).read_text(encoding="utf-8")

    def unguarded(self, text):
        """Top-level statements after the functions that stand outside a try."""
        body = text[text.index("\n$warn = $true\n"):]
        return [line for line in body.splitlines()
                if line and not line[0].isspace() and not line.startswith("#") and not TOP_LEVEL.match(line)]

    def test_never_fails_the_step(self):
        exits = re.findall(r"(?im)^\s*exit\b.*$", self.text)
        self.assertEqual([line.strip() for line in exits], ["exit 0"])
        self.assertTrue(self.text.rstrip().endswith("exit 0"))
        self.assertNotRegex(self.text, r"\$LASTEXITCODE\s*=|throw\s+'Warm-up failed")
        # The work and the reporting (annotation, step summary) all run inside a try.
        self.assertEqual(self.unguarded(self.text), [])
        unwrapped = self.text.replace("\nexit 0", "\n'x' | Out-File $env:GITHUB_STEP_SUMMARY\nexit 0")
        self.assertEqual(self.unguarded(unwrapped), ["'x' | Out-File $env:GITHUB_STEP_SUMMARY"])

    def test_bounded_and_reported(self):
        budget = re.search(r"\[int\] \$BudgetSeconds = (\d+)", self.text)
        self.assertIsNotNone(budget)
        self.assertLessEqual(int(budget.group(1)), 180)
        self.assertIn("GITHUB_STEP_SUMMARY", self.text)
        # One annotation, a warning, and only when the warm-up did not get WebView2 warm.
        commands = re.findall(r'"::(\w+)', self.text)
        self.assertEqual(commands, ["warning"])
        self.assertRegex(self.text, r'(?m)^\s*if \(\$warn\) \{ Write-Host "::warning title=')
        self.assertIn("$warn = $true", self.text)
        self.assertRegex(self.text, r"(?s)if \(\$warm\) \{\s*\$warn = \$false")
        self.assertNotIn("::notice", self.text)

    def test_outcomes_are_named(self):
        # The budget label only when the warm-up itself stopped the probe at the
        # budget; the probe's own 60 s timeout is a slow start, apart from a
        # WebView2 failure.
        self.assertIn("elseif ($outOfBudget -and $killed) { $result = 'no page within the budget' }", self.text)
        self.assertIn("$probeGaveUp = 'FAIL  webview2: the page did not load'", self.text)
        self.assertIn("{ $result = 'probe gave up after 60 s without a page' }", self.text)
        self.assertIn("elseif ($out.Contains('probe: failed:')) { $result = 'WebView2 reported a failure", self.text)
        failure = self.text.index("$out.Contains('probe: failed:')")
        self.assertLess(failure, self.text.index("$out.Contains($probeGaveUp)"))

    def test_stops_the_probe_at_its_first_page(self):
        # No wait after "probe: page finished": the probe's later checks (one
        # fetches https://example.com) are the tests', not the warm-up's.
        loop = self.text[self.text.index("while ($true) {"):self.text.index("} finally {", self.text.index("while ($true) {"))]
        self.assertIn("probe: page finished:", loop)
        self.assertNotIn("WaitForExit", loop)

    def test_touches_only_its_own_browsers_and_folder(self):
        self.assertNotRegex(self.text, r"(?i)Stop-Process\s+-Name|taskkill|Get-Process\s+msedgewebview2")
        self.assertIn("webview2-warmup-", self.text)
        self.assertNotRegex(self.text, r"(?i)results\.txt|Invoke-WebRequest|Start-Process[^\n]*Setup")


if __name__ == "__main__":
    unittest.main()
