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
    def test_dependency_dashboard_is_disabled(self):
        dashboard = CONFIG["dependencyDashboard"]
        self.assertIsInstance(dashboard, dict)
        self.assertEqual(set(dashboard), {"enabled"})
        self.assertIs(dashboard["enabled"], False)

    def test_automatic_merges_have_only_narrow_maintenance_rules(self):
        self.assertIs(CONFIG["automerge"], False)
        self.assertIs(CONFIG["ignoreTests"], False)
        self.assertIs(CONFIG["platformAutomerge"], True)
        self.assertEqual(CONFIG["automergeStrategy"], "squash")
        rules = CONFIG["packageRules"]
        self.assertEqual(rules[0]["matchPackageNames"], ["*"])
        self.assertIs(rules[0]["automerge"], False)
        allow = {}
        playwright_rule = None
        for rule in rules:
            if rule.get("automerge") is True:
                self.assertIn(rule["matchManagers"], (["github-actions"], ["custom.regex"]))
                self.assertEqual(
                    set(rule["matchUpdateTypes"]),
                    {"digest", "patch", "minor", "major"},
                )
                self.assertEqual(
                    CONFIG["branchPrefix"] + rule["additionalBranchPrefix"],
                    "renovate/maintenance-",
                )
                path, = rule["matchFileNames"]
                deps = {dep.encode() for dep in rule["matchDepNames"]}
                allow.setdefault(path.encode(), set()).update(deps)
                if path == "scripts/test-home-browser.sh":
                    playwright_rule = rule
        expected = {path: set(deps) for path, (_, deps) in POLICY.MAINTENANCE_TARGETS.items()}
        self.assertEqual(allow, expected)
        self.assertIsNotNone(playwright_rule)
        self.assertEqual(playwright_rule["groupName"], "Playwright browser test runtime")
        self.assertEqual(playwright_rule["minimumReleaseAge"], "3 days")
        automerge_deps = {dep for deps in allow.values() for dep in deps}
        for manual_dep in (b"espressif/esp-matter", b"esp-flasher-stub", b"qrcode-generator"):
            self.assertNotIn(manual_dep, automerge_deps)

    def test_mcr_playwright_allows_missing_docker_release_timestamp(self):
        rules = CONFIG["packageRules"]
        playwright_idx = next(
            idx
            for idx, rule in enumerate(rules)
            if rule.get("automerge") is True
            and rule.get("matchFileNames") == ["scripts/test-home-browser.sh"]
        )
        self.assertNotIn("minimumReleaseAgeBehaviour", rules[playwright_idx])
        behaviour_rules = [
            (idx, rule)
            for idx, rule in enumerate(rules)
            if "minimumReleaseAgeBehaviour" in rule
        ]
        self.assertEqual(len(behaviour_rules), 1)
        idx, rule = behaviour_rules[0]
        self.assertGreater(idx, playwright_idx)
        self.assertEqual(rule["minimumReleaseAgeBehaviour"], "timestamp-optional")
        self.assertEqual(rule["matchManagers"], ["custom.regex"])
        self.assertEqual(rule["matchFileNames"], ["scripts/test-home-browser.sh"])
        self.assertEqual(rule["matchDepNames"], ["mcr.microsoft.com/playwright"])
        self.assertNotIn("automerge", rule)
        self.assertNotIn("minimumReleaseAge", rule)

    def test_playwright_group_prevents_partial_release_age_splits(self):
        rules = CONFIG["packageRules"]
        playwright_idx = next(
            idx
            for idx, rule in enumerate(rules)
            if rule.get("automerge") is True
            and rule.get("matchFileNames") == ["scripts/test-home-browser.sh"]
        )
        playwright_rule = rules[playwright_idx]
        self.assertEqual(playwright_rule["internalChecksFilter"], "none")
        self.assertEqual(playwright_rule["prCreation"], "not-pending")
        self.assertEqual(playwright_rule["minimumReleaseAge"], "3 days")
        self.assertEqual(
            [idx for idx, rule in enumerate(rules) if "internalChecksFilter" in rule],
            [playwright_idx],
        )
        self.assertEqual(
            [idx for idx, rule in enumerate(rules) if "prCreation" in rule],
            [playwright_idx],
        )

        group_size_rules = [
            (idx, rule)
            for idx, rule in enumerate(rules)
            if "minimumGroupSize" in rule
        ]
        self.assertEqual(len(group_size_rules), 1)
        group_size_idx, group_size_rule = group_size_rules[0]
        self.assertGreater(group_size_idx, playwright_idx)
        self.assertEqual(group_size_rule["matchManagers"], ["custom.regex"])
        self.assertEqual(group_size_rule["matchFileNames"], ["scripts/test-home-browser.sh"])
        self.assertEqual(
            group_size_rule["matchDepNames"],
            ["playwright", "mcr.microsoft.com/playwright"],
        )
        self.assertEqual(set(group_size_rule["matchUpdateTypes"]), {"patch", "minor", "major"})
        self.assertEqual(group_size_rule["minimumGroupSize"], 3)
        self.assertNotIn("automerge", group_size_rule)
        self.assertNotIn("minimumReleaseAge", group_size_rule)
        self.assertNotIn("minimumReleaseAgeBehaviour", group_size_rule)

    def test_custom_managers_extract_the_actual_pins(self):
        expected = {
            "espressif/esp-matter": ("esp-matter-toolchain.txt", 1),
            "esp-flasher-stub": ("scripts/verify-vendored-stub.sh", 1),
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
            source = ROOT / relative
            workflow.write_bytes(source.read_bytes())
            workflow.chmod(source.stat().st_mode & 0o777)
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

    def bump_pin(self, path, version=None):
        actions = {
            b".github/workflows/renovate.yml": b"renovatebot/github-action",
            b".github/workflows/build.yml": b"actions/setup-node",
        }
        action = actions[path]

        def update(_repo, workflow):
            current = workflow.read_bytes()
            if version is None:
                pattern = re.compile(rb"(" + re.escape(action) + rb"@)[a-f0-9]{40}")
                content, count = pattern.subn(rb"\g<1>" + b"1" * 40, current)
            else:
                pattern = re.compile(
                    rb"(" + re.escape(action)
                    + rb"@)[a-f0-9]{40}([ \t]+#[ \t]+v)[0-9]+\.[0-9]+\.[0-9]+"
                )
                content, count = pattern.subn(
                    rb"\g<1>" + b"1" * 40 + rb"\g<2>" + version.encode(), current
                )
            self.assertEqual(count, 1)
            self.assertNotEqual(current, content)
            workflow.write_bytes(content)
        return update

    def bump_node_version(self, target_version):
        pattern = re.compile(rb"(?m)^([ \t]*node-version:[ \t]*)'[^']+'")

        def update(_repo, workflow):
            current = workflow.read_bytes()
            content, count = pattern.subn(rb"\g<1>'" + target_version.encode() + b"'", current)
            self.assertEqual(count, 1)
            self.assertNotEqual(current, content)
            workflow.write_bytes(content)
        return update

    def bump_playwright(self, version, digest=b"1" * 64):
        def update(_repo, workflow):
            current = workflow.read_bytes()
            content = re.sub(
                rb'(\.version !== ")[0-9]+\.[0-9]+\.[0-9]+(")',
                rb"\g<1>" + version.encode() + rb"\g<2>",
                current,
            )
            content = re.sub(
                rb"(\bplaywright@)[0-9]+\.[0-9]+\.[0-9]+\b",
                rb"\g<1>" + version.encode(),
                content,
            )
            content = re.sub(
                rb"(image='mcr\.microsoft\.com/playwright:v)[0-9]+\.[0-9]+\.[0-9]+(-noble@sha256:)[0-9a-f]{64}(')",
                rb"\g<1>" + version.encode() + rb"\g<2>" + digest + rb"\g<3>",
                content,
            )
            self.assertNotEqual(current, content)
            workflow.write_bytes(content)
        return update

    def test_maintenance_action_pins_allow_same_and_cross_major_bumps(self):
        for path in (b".github/workflows/renovate.yml", b".github/workflows/build.yml"):
            with self.subTest(path=path, kind="same-major"):
                self.run_gate(path, self.bump_pin(path))
            with self.subTest(path=path, kind="cross-major"):
                self.run_gate(path, self.bump_pin(path, "99.0.0"))

    def test_node_runtime_bumps_are_allowed_in_host_test_job(self):
        path = b".github/workflows/build.yml"
        for version in ("27", "26.1.0"):
            with self.subTest(version=version):
                self.run_gate(path, self.bump_node_version(version))

    def current_playwright_version(self):
        match = re.search(
            r"playwright@([0-9]+\.[0-9]+\.[0-9]+)",
            (ROOT / "scripts/test-home-browser.sh").read_text(),
        )
        self.assertIsNotNone(match)
        return match[1]

    def next_playwright_versions(self):
        current = self.current_playwright_version()
        major, minor, _patch = (int(part) for part in current.split("."))
        return current, f"{major}.{minor + 1}.0", f"{major + 1}.0.0"

    def test_playwright_aligned_and_digest_only_bumps_are_allowed(self):
        path = b"scripts/test-home-browser.sh"
        for version in self.next_playwright_versions():
            with self.subTest(version=version):
                self.run_gate(path, self.bump_playwright(version))

    def test_firmware_changes_never_pass_as_maintenance(self):
        path = b".github/workflows/build.yml"
        bump = self.bump_pin(path)

        def extra_file(repo, workflow):
            bump(repo, workflow)
            (repo / "firmware.cpp").write_text("// Firmware change.\n")

        self.run_gate(path, extra_file, "exactly one allowlisted")
        self.run_gate(path, extra_file, branch="renovate/espressif-idf-6.x")

    def test_other_workflow_and_script_changes_are_rejected(self):
        renovate_path = b".github/workflows/renovate.yml"

        def extra_step(_repo, workflow):
            workflow.write_text(workflow.read_text() + "\n      - run: echo fixture\n")

        self.run_gate(renovate_path, extra_step, "allowed dependency pins")

        def unpinned_tag(_repo, workflow):
            workflow.write_text(re.sub(r"@[0-9a-f]{40}", "@v48", workflow.read_text(), count=1))

        self.run_gate(renovate_path, unpinned_tag, "commit-pinned action")

        def executable(repo, workflow):
            self.bump_pin(renovate_path)(repo, workflow)
            workflow.chmod(0o755)

        self.run_gate(renovate_path, executable, "preserve the file mode")

        browser_path = b"scripts/test-home-browser.sh"
        _, next_minor, _ = self.next_playwright_versions()

        def drop_executable(repo, workflow):
            self.bump_playwright(next_minor)(repo, workflow)
            workflow.chmod(0o644)

        self.run_gate(browser_path, drop_executable, "preserve the file mode")

        def mismatched_playwright(_repo, workflow):
            text = workflow.read_text()
            text = re.sub(
                r"(mcr\.microsoft\.com/playwright:v)[0-9]+\.[0-9]+\.[0-9]+(-noble@sha256:)[0-9a-f]{64}",
                r"\g<1>" + next_minor + r"\g<2>" + "1" * 64,
                text,
            )
            workflow.write_text(text)

        self.run_gate(browser_path, mismatched_playwright, "versions aligned")

        def alter_docker_flags(repo, workflow):
            self.bump_playwright(next_minor)(repo, workflow)
            workflow.write_text(workflow.read_text().replace("--network none ", ""))

        self.run_gate(browser_path, alter_docker_flags, "allowed dependency pins")

    def test_node_pins_are_only_allowed_in_the_host_test_job(self):
        path = b".github/workflows/build.yml"

        def move_node(_repo, workflow):
            text = workflow.read_text()
            node = re.search(r"(?m)^        uses: actions/setup-node@.*$", text)[0]
            text = text.replace(node, "        run: echo fixture", 1)
            text = text.replace("  compile_esp32s3:\n",
                                "  compile_esp32s3:\n" + node + "\n", 1)
            workflow.write_text(text)

        self.run_gate(path, move_node, "host-test job")

        def move_node_version(_repo, workflow):
            text = workflow.read_text()
            version = re.search(r"(?m)^          node-version: .*$", text)[0]
            text = text.replace(version + "\n", "", 1)
            text = text.replace("  compile_esp32s3:\n",
                                "  compile_esp32s3:\n" + version + "\n", 1)
            workflow.write_text(text)

        self.run_gate(path, move_node_version, "host-test job")

        def non_version_node(_repo, workflow):
            text = workflow.read_text()
            text = re.sub(r"node-version: '[^']+'", "node-version: 'lts/*'", text, count=1)
            workflow.write_text(text)

        self.run_gate(path, non_version_node, "host-test job")
