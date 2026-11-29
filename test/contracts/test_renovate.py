"""Renovate extraction and protected maintenance-branch contracts."""
import importlib.util
import json
import re
import subprocess
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("pr_metadata", ROOT / "scripts/check-pr-metadata.py")
POLICY = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(POLICY)
CONFIG = json.loads((ROOT / ".github/renovate.json").read_text())


class RenovateConfiguration(unittest.TestCase):
    def test_automatic_merges_have_only_narrow_maintenance_rules(self):
        self.assertIs(CONFIG["automerge"], False)
        self.assertIs(CONFIG["ignoreTests"], False)
        self.assertIs(CONFIG["platformAutomerge"], True)
        self.assertEqual(CONFIG["automergeStrategy"], "squash")
        rules = CONFIG["packageRules"]
        self.assertEqual(rules[0]["matchPackageNames"], ["*"])
        self.assertIs(rules[0]["automerge"], False)
        allow = {}
        for rule in rules:
            if rule.get("automerge") is True:
                self.assertEqual(rule["matchManagers"], ["github-actions"])
                self.assertEqual(set(rule["matchUpdateTypes"]), {"digest", "minor", "patch"})
                self.assertEqual(CONFIG["branchPrefix"] + rule["additionalBranchPrefix"],
                                 "renovate/maintenance-")
                path, = rule["matchFileNames"]
                action, = rule["matchDepNames"]
                allow[path.encode()] = action.encode()
        self.assertEqual(allow, POLICY.MAINTENANCE_ACTIONS)

    def test_custom_managers_extract_the_actual_pins(self):
        expected = {
            "espressif/esp-matter": ("esp-matter-toolchain.txt", 1),
            "esptool-js": ("installer/index.html", 1),
            "qrcode-generator": ("main/www/ui.html", 1),
            "mcr.microsoft.com/playwright": ("scripts/test-home-browser.sh", 1),
            "playwright": ("scripts/test-home-browser.sh", 2),
        }
        self.assertNotIn(
            "espressif/idf",
            {manager["depNameTemplate"] for manager in CONFIG["customManagers"]},
        )
        for manager in CONFIG["customManagers"]:
            name = manager["depNameTemplate"]
            path, count = expected.pop(name)
            pattern, = manager["managerFilePatterns"]
            self.assertRegex(path, pattern.removeprefix("/").removesuffix("/").replace(r"\/", "/"))
            content = (ROOT / path).read_text()
            extracted = [
                match.groupdict() for entry in manager["matchStrings"]
                for match in re.finditer(entry.replace("(?<", "(?P<"), content)
            ]
            self.assertEqual(len(extracted), count, name)
            self.assertEqual(len({match["currentValue"] for match in extracted}), 1, name)
            if manager["datasourceTemplate"] == "docker":
                self.assertRegex(extracted[0]["currentDigest"], r"^sha256:[a-f0-9]{64}$")
        self.assertEqual(expected, {})

    def test_renovate_cannot_dispatch_a_release(self):
        renovate = (ROOT / ".github/workflows/renovate.yml").read_text()
        release = (ROOT / ".github/workflows/ota-release.yml").read_text()
        self.assertRegex(renovate, r"(?m)^\s*if: github\.ref == 'refs/heads/main'$")
        self.assertIn("secrets.RENOVATE_TOKEN", renovate)
        self.assertNotIn("OTA_SIGNING_KEY", renovate)
        self.assertRegex(release, r"(?m)^on:\n  workflow_dispatch:\n")
        self.assertNotIn("workflow_run:", release)


class RenovateMaintenanceScope(unittest.TestCase):
    def run_gate(self, path, updates, failure=None, branch="renovate/maintenance-example"):
        with TemporaryDirectory() as temporary:
            repo = Path(temporary)
            relative = path.decode()

            check_output = subprocess.check_output

            def run_git(*args):
                return check_output(
                    ["git", "-C", temporary, "-c", "user.name=Fixture",
                     "-c", "user.email=fixture@example.invalid", "-c", "commit.gpgsign=false",
                     "-c", "core.hooksPath=/dev/null", *args], stderr=subprocess.DEVNULL,
                )

            run_git("init", "--quiet")
            workflow = repo / relative
            workflow.parent.mkdir(parents=True)
            workflow.write_bytes((ROOT / relative).read_bytes())
            run_git("add", ".")
            run_git("commit", "--quiet", "-m", "Base")
            base = run_git("rev-parse", "HEAD").decode().strip()
            updates(repo, workflow)
            run_git("add", ".")
            run_git("commit", "--quiet", "-m", "Candidate")
            head = run_git("rev-parse", "HEAD").decode().strip()
            live = {"base": {"sha": base}, "head": {"sha": head, "ref": branch}}

            with patch.object(POLICY.subprocess, "check_output",
                              side_effect=lambda command, **_: run_git(*command[1:])):
                if failure is None:
                    POLICY.check_renovate_maintenance(live)
                else:
                    with self.assertRaisesRegex(ValueError, failure):
                        POLICY.check_renovate_maintenance(live)

    def bump_pin(self, path):
        action = POLICY.MAINTENANCE_ACTIONS[path]
        pattern = re.compile(rb"(" + re.escape(action) + rb"@)[a-f0-9]{40}")

        def update(_repo, workflow):
            current = workflow.read_bytes()
            content, count = pattern.subn(rb"\g<1>" + b"1" * 40, current)
            self.assertEqual(count, 1)
            self.assertNotEqual(current, content)
            workflow.write_bytes(content)
        return update

    def test_same_major_maintenance_pin_is_always_exactly_scoped(self):
        for path in POLICY.MAINTENANCE_ACTIONS:
            with self.subTest(path=path):
                self.run_gate(path, self.bump_pin(path))

    def test_firmware_changes_never_pass_as_maintenance(self):
        path = b".github/workflows/build.yml"
        bump = self.bump_pin(path)

        def extra_file(repo, workflow):
            bump(repo, workflow)
            (repo / "firmware.cpp").write_text("// Firmware change.\n")

        self.run_gate(path, extra_file, "exactly one allowlisted")
        self.run_gate(path, extra_file, branch="renovate/espressif-idf-6.x")

    def test_other_workflow_changes_are_rejected(self):
        path = b".github/workflows/renovate.yml"

        def extra_step(_repo, workflow):
            workflow.write_text(workflow.read_text() + "\n      - run: echo fixture\n")

        self.run_gate(path, extra_step, "more than the same-major")

        def major(_repo, workflow):
            workflow.write_text(re.sub(r"# v[0-9]+\.", "# v999.", workflow.read_text(), count=1))

        self.run_gate(path, major, "more than the same-major")

        def executable(repo, workflow):
            self.bump_pin(path)(repo, workflow)
            workflow.chmod(0o755)

        self.run_gate(path, executable, "preserve the workflow file mode")

    def test_node_pin_is_only_allowed_in_the_host_test_job(self):
        path = b".github/workflows/build.yml"

        def move_node(_repo, workflow):
            text = workflow.read_text()
            node = re.search(r"(?m)^        uses: actions/setup-node@.*$", text)[0]
            text = text.replace(node, "        run: echo fixture", 1)
            text = text.replace("  compile_esp32s3:\n",
                                "  compile_esp32s3:\n" + node + "\n", 1)
            workflow.write_text(text)

        self.run_gate(path, move_node, "host-test job")
