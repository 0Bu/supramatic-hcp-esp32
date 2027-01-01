"""Small, hardware-free build and trust contracts with negative controls."""

import copy
import csv
import importlib.util
import io
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("pr_metadata", ROOT / "scripts/check-pr-metadata.py")
metadata = importlib.util.module_from_spec(spec)
spec.loader.exec_module(metadata)


def number(text):
    match = re.fullmatch(r"(0[xX][0-9a-fA-F]+|[0-9]+)([kKmM]?)", text.strip())
    if not match:
        raise ValueError("invalid partition number")
    return int(match[1], 16 if match[1].lower().startswith("0x") else 10) * {"": 1, "k": 1024, "m": 1024 * 1024}[match[2].lower()]


def partition_contract(text):
    entries = []
    for row in csv.reader(io.StringIO(text)):
        if not row or not row[0].strip() or row[0].lstrip().startswith("#"):
            continue
        if len(row) not in (5, 6):
            raise ValueError("partition needs 5 or 6 fields")
        name, kind, subtype, offset, size = (field.strip() for field in row[:5])
        start, length = number(offset), number(size)
        if start < 0x9000 or length == 0 or start + length > 8 * 1024 * 1024:
            raise ValueError("partition outside AtomS3 Lite flash")
        if start % 4096 or length % 4096 or (kind == "app" and start % 65536):
            raise ValueError("partition alignment")
        entries.append((name, kind, subtype, start, length))
    by_name = {row[0]: row for row in entries}
    if len(by_name) != len(entries):
        raise ValueError("duplicate partition")
    for left, right in zip(sorted(entries, key=lambda row: row[3]), sorted(entries, key=lambda row: row[3])[1:]):
        if left[3] + left[4] > right[3]:
            raise ValueError("overlapping partitions")
    if by_name["nvs"][1:3] != ("data", "nvs") or by_name["nvs"][4] < 0x6000:
        raise ValueError("missing NVS capacity")
    if by_name["otadata"][1:3] != ("data", "ota") or by_name["otadata"][4] != 0x2000:
        raise ValueError("invalid OTA selection partition")
    for slot in ("ota_0", "ota_1"):
        if by_name[slot][1:3] != ("app", slot) or by_name[slot][4] < 0x200000:
            raise ValueError("OTA slot cannot hold planned profiles")
    if by_name["ota_0"][4] != by_name["ota_1"][4]:
        raise ValueError("OTA slots must have equal capacity")


class BuildContracts(unittest.TestCase):
    def test_immutable_toolchain_pin_and_reader(self):
        pin = (ROOT / "esp-idf-toolchain.txt").read_text().strip()
        self.assertRegex(pin, r"^v[0-9]+\.[0-9]+\.[0-9]+@sha256:[0-9a-f]{64}$")
        self.assertNotEqual(pin.split(":")[-1], "0" * 64)
        actual = subprocess.check_output(["bash", str(ROOT / "scripts/idf-version.sh"), "--image"], text=True)
        self.assertEqual(actual.strip(), f"ghcr.io/0bu/idf:{pin}")
        matter_pin = (ROOT / "esp-matter-toolchain.txt").read_text().strip()
        self.assertRegex(matter_pin, r"^[A-Za-z0-9._-]+@sha256:[0-9a-f]{64}$")
        self.assertNotEqual(matter_pin.split(":")[-1], "0" * 64)

    def test_partition_layout(self):
        partition_contract((ROOT / "partitions.csv").read_text())

    def test_managed_dependency_manifest_matches_lock(self):
        lock = json.loads((ROOT / "dependencies.lock.json").read_text())
        self.assertEqual(set(lock["managed"]), {"espressif/mdns", "espressif/libsodium", "espressif/json_generator", "espressif/json_parser", "espressif/jsmn"})
        self.assertEqual([c["name"] for c in lock["components"]], ["esp-homekit-sdk"])
        subprocess.run(["python3", str(ROOT / "scripts/fetch-components.py"), "--check"], check=True)

    def test_docker_image_and_resource_contract_without_docker(self):
        with tempfile.TemporaryDirectory(prefix="supramatic-docker-contract-") as directory:
            path = Path(directory)
            fake_docker = path / "docker"
            fake_docker.write_text('#!/bin/sh\nprintf "%s\\n" "$@" > "$DOCKER_ARGS"\n')
            fake_docker.chmod(0o755)
            output = path / "arguments"
            env = dict(os.environ, PATH=f"{path}:{os.environ['PATH']}", DOCKER_ARGS=str(output))
            idf_image = subprocess.check_output(
                ["bash", str(ROOT / "scripts/idf-version.sh"), "--image"], text=True
            ).strip()
            matter_image = "ghcr.io/0bu/esp-matter:" + (ROOT / "esp-matter-toolchain.txt").read_text().strip()
            for mode, cpus, memory, nested_jobs in (("0", "1.5", "1800m", "-j1"), ("1", "2", "5g", "-j2")):
                env["SUPRAMATIC_CI_BUILD"] = mode
                for wrapper, image in (("idf-docker.sh", idf_image), ("matter-docker.sh", matter_image)):
                    with self.subTest(wrapper=wrapper, hosted=mode):
                        subprocess.run(
                            ["bash", str(ROOT / "scripts" / wrapper), "idf.py", "a spaced argument"],
                            env=env, check=True, capture_output=True, text=True,
                        )
                        arguments = output.read_text().splitlines()
                        self.assertEqual(arguments[arguments.index("--cpus") + 1], cpus)
                        self.assertEqual(arguments[arguments.index("--memory") + 1], memory)
                        self.assertIn("IDF_CCACHE_ENABLE=0", arguments)
                        self.assertIn("CCACHE_DISABLE=1", arguments)
                        self.assertIn(image, arguments)
                        self.assertEqual(arguments[-2:], ["idf.py", "a spaced argument"])
                        if wrapper == "matter-docker.sh":
                            self.assertIn(f"SUPRAMATIC_CI_BUILD={mode}", arguments)

                with self.subTest(nested_ninja=mode):
                    subprocess.run(
                        ["bash", str(ROOT / "scripts/matter-ninja.sh"), "-C", "a spaced directory"],
                        env=dict(env, SUPRAMATIC_REAL_NINJA=str(fake_docker)), check=True,
                    )
                    self.assertEqual(output.read_text().splitlines(), [nested_jobs, "-C", "a spaced directory"])

    def test_partition_negative_controls(self):
        valid = """nvs,data,nvs,0x9000,0x6000
otadata,data,ota,0xf000,0x2000
ota_0,app,ota_0,0x20000,0x300000
ota_1,app,ota_1,0x320000,0x300000
"""
        partition_contract(valid)
        bad_cases = [
            valid.replace("0x320000", "0x300000"),
            valid.replace("0x300000", "0x700000"),
            valid.replace("0x320000", "0x320001"),
            valid.replace("0x6000", "0x1000"),
            valid.replace("0x320000,0x300000", "0x320000,0x2f0000"),
        ]
        for changed in bad_cases:
            with self.subTest(changed=changed), self.assertRaises(ValueError):
                partition_contract(changed)

    def test_both_profiles_are_explicit(self):
        for profile, required, forbidden in (
            ("bus_only", "SUPRAMATIC_HCP_RESPONDER", "SUPRAMATIC_HOMEKIT"),
            ("homekit", "SUPRAMATIC_HOMEKIT", "SUPRAMATIC_HOMEKIT_PROBE"),
        ):
            text = (ROOT / "profiles" / profile / "sdkconfig.defaults").read_text()
            self.assertRegex(text, rf"(?m)^CONFIG_{required}=y$")
            self.assertNotRegex(text, rf"(?m)^CONFIG_{forbidden}=y$")
        build = (ROOT / "scripts/ci-build-all.sh").read_text()
        self.assertIn("profiles=(bus_only homekit)", build)
        self.assertIn("-DIDF_TARGET=esp32s3", build)
        self.assertIn("-DSUPRAMATIC_PROFILE=$profile", build)
        self.assertIn("ESP_MATTER_PATH and Matter/CHIP git metadata are required", build)
        matter = json.loads((ROOT / "dependencies.lock.json").read_text()).get("matter", {})
        self.assertRegex(matter.get("esp_matter_commit", ""), r"^[0-9a-f]{40}$")
        self.assertRegex(matter.get("chip_commit", ""), r"^[0-9a-f]{40}$")

    def test_no_publish_or_secret_in_build_workflow(self):
        text = (ROOT / ".github/workflows/build.yml").read_text()
        self.assertNotIn("secrets.", text)
        self.assertNotRegex(text, r"(?m)^\s+(?:contents|pages|packages|actions): write\s*$")
        self.assertNotIn("pull_request_target:", text)
        host_job, sdk_and_build = text.split("  compile_esp32s3:\n")
        idf_job, matter_and_build = sdk_and_build.split("  compile_matter:\n")
        matter_job, bridge_and_build = matter_and_build.split("  compile_ulp_bridge:\n")
        bridge_job, required_job = bridge_and_build.split("  build:\n")
        for job in (idf_job, matter_job, bridge_job):
            self.assertNotIn("needs:", job)
        self.assertNotIn("SUPRAMATIC_CI_BUILD", host_job)
        self.assertIn("SUPRAMATIC_CI_BUILD: '1'", idf_job)
        for job in (matter_job, bridge_job):
            self.assertIn("env: *sdk_build_env", job)
        for job, command in (
            (idf_job, "scripts/idf-docker.sh scripts/ci-build-all.sh"),
            (matter_job, "scripts/matter-docker.sh scripts/ci-build-all.sh homekit_matter"),
            (bridge_job, "scripts/ci-build-ulp-bridge.sh"),
        ):
            self.assertIn(command, job)
            self.assertEqual(text.count(command), 1)
        self.assertIn(
            "needs: [mechanical_gates, compile_esp32s3, compile_matter, compile_ulp_bridge]", required_job)
        self.assertIn("if: always()", required_job)
        for variable, job in (
            ("MECHANICAL_RESULT", "mechanical_gates"),
            ("COMPILE_RESULT", "compile_esp32s3"),
            ("MATTER_RESULT", "compile_matter"),
            ("BRIDGE_RESULT", "compile_ulp_bridge"),
        ):
            self.assertIn(f"{variable}: ${{{{ needs.{job}.result }}}}", required_job)
            self.assertIn(f'test "${variable}" = success', required_job)
        self.assertLess(text.index("run: python3 scripts/fetch-components.py\n"),
                        text.index("run: ./scripts/verify-vendored-esptool-js.sh --source\n"))
        self.assertLess(text.index("run: ./scripts/verify-vendored-esptool-js.sh --source\n"),
                        text.index("run: scripts/run-contract-tests.sh"))
        self.assertIn("./scripts/verify-vendored-esptool-js.sh --source", host_job)
        self.assertIn("tools/agent-hooks/selftest.sh", host_job)
        self.assertNotIn("if: github.event_name != 'pull_request'", host_job)
        for sdk_job in (idf_job, matter_job, bridge_job):
            self.assertIn("if: github.event_name != 'pull_request'", sdk_job)
        self.assertIn("if [ \"$EVENT_NAME\" = pull_request ]; then", required_job)
        self.assertLess(required_job.index('test "$MECHANICAL_RESULT" = success'),
                        required_job.index('if [ "$EVENT_NAME" = pull_request ]; then'))

    def test_pages_deploy_uses_archive_success_when_packaging_is_skipped(self):
        workflow = (ROOT / ".github/workflows/ota-release.yml").read_text()
        deploy = workflow.split("\n  deploy:\n", 1)[1].split("\n  github_release:\n", 1)[0]
        self.assertRegex(deploy, r"(?m)^    needs: archive$")
        self.assertIn("    if: ${{ !cancelled() && needs.archive.result == 'success' }}\n", deploy)

    def test_github_release_runs_only_on_published_deploy(self):
        workflow = (ROOT / ".github/workflows/ota-release.yml").read_text()
        archive_job = workflow.split("\n  archive:\n", 1)[1].split("\n  deploy:\n", 1)[0]
        release_job = workflow.split("\n  github_release:\n", 1)[1]
        self.assertIn("--resume-current", archive_job)
        self.assertIn("needs.preflight.outputs.resume == 'true'", archive_job)
        self.assertRegex(release_job, r"(?m)^    needs: \[preflight, package, archive, deploy\]$")
        self.assertIn("inputs.publish && needs.deploy.result == 'success'", release_job)
        self.assertIn("needs.package.result == 'success'", release_job)
        self.assertIn("needs.preflight.outputs.resume == 'true' && needs.archive.result == 'success'", release_job)
        self.assertNotIn("redeploy_current", release_job)
        self.assertIn("      contents: write\n", release_job)
        self.assertNotIn("pages: write", release_job)
        self.assertNotIn("OTA_SIGNING_KEY", release_job)
        self.assertIn('test "$GITHUB_REF" = refs/heads/main', release_job)
        self.assertIn("fetch-depth: 0", release_job)
        self.assertIn("fetch-tags: false", release_job)
        self.assertIn("--verify-resume-commit", release_job)
        self.assertIn("python3 scripts/publish-github-release.py", release_job)

    def test_actions_are_commit_pinned(self):
        for path in sorted((ROOT / ".github/workflows").glob("*.yml")):
            for action in re.findall(r"(?m)^\s*(?:-\s*)?uses:\s*([^\s#]+)", path.read_text()):
                self.assertRegex(action, r"^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+@[0-9a-f]{40}$")

    def test_pr_policy_uses_base_only(self):
        text = (ROOT / ".github/workflows/pr-policy.yml").read_text()
        self.assertIn("pull_request_target:", text)
        self.assertIn("ref: ${{ github.event.pull_request.base.sha }}", text)
        self.assertNotIn("ref: ${{ github.event.pull_request.head", text)
        self.assertIn("python3 scripts/check-pr-metadata.py", text)
        self.assertIn("--slurp", text)
        self.assertNotIn("--slurp --jq", text)
        self.assertNotIn("--jq --slurp", text)
        self.assertIn("| jq '[.[][] | {filename: .filename}]'", text)
        self.assertIn("--files", text)
        self.assertNotIn("secrets.", text)


class MetadataContracts(unittest.TestCase):
    def setUp(self):
        head = "b" * 40
        self.live = {
            "number": 1,
            "state": "open",
            "base": {"repo": {"full_name": "owner/supramatic-hcp-esp32"}, "ref": "main", "sha": "a" * 40},
            "head": {"repo": {"full_name": "owner/supramatic-hcp-esp32"}, "sha": head, "ref": "agentic_setup_firmware"},
            "title": "Add bounded HCP responder",
            "body": (
                f"- [x] `$local-checks` passed (host-only) @ {head}\n"
                f"- [x] `$project-review` clean @ {head}\n"
            ),
        }
        self.event = {"repository": {"full_name": "owner/supramatic-hcp-esp32"}, "pull_request": copy.deepcopy(self.live)}

    def test_current_metadata(self):
        metadata.check(self.event, self.live)
        metadata.check(self.event, self.live, [{"filename": "docs/BUILD.md"}])

    def test_reject_stale_head_and_base(self):
        for side in ("head", "base"):
            live = copy.deepcopy(self.live)
            live[side]["sha"] = "c" * 40
            with self.subTest(side=side), self.assertRaises(ValueError):
                metadata.check(self.event, live)

    def test_reject_wrong_repository_state_or_title(self):
        for field in ("repository", "state", "title"):
            live = copy.deepcopy(self.live)
            if field == "repository":
                live["base"]["repo"]["full_name"] = "another/repository"
            elif field == "state":
                live["state"] = "closed"
            else:
                live["title"] = " "
            with self.subTest(field=field), self.assertRaises(ValueError):
                metadata.check(self.event, live)

    def test_sha_bound_stamps_and_renovate_exemption(self):
        head = self.live["head"]["sha"]
        missing = copy.deepcopy(self.live)
        missing["body"] = f"- [x] `$local-checks` passed @ {head}\n"
        with self.assertRaises(ValueError):
            metadata.check(self.event, missing, [{"filename": "docs/BUILD.md"}])

        stale = copy.deepcopy(self.live)
        stale["body"] = (
            f"- [x] `$local-checks` passed @ {'c' * 40}\n"
            f"- [x] `$project-review` clean @ {head}\n"
        )
        with self.assertRaises(ValueError):
            metadata.check(self.event, stale, [{"filename": "docs/BUILD.md"}])

        for path in ("main/logic/garage_commands.hpp", "main/provisioning.cpp"):
            with self.subTest(path=path), self.assertRaises(ValueError):
                metadata.check(self.event, self.live, [{"filename": path}])

        with self.assertRaises(ValueError):
            metadata.check(self.event, self.live, [{"filename": "main/ota.cpp"}])

        full = copy.deepcopy(self.live)
        full["body"] += (
            f"- [x] `$hcp-motion-audit` clean @ {head}\n"
            f"- [x] `$heap-safety-review` clean @ {head}\n"
        )
        metadata.check(self.event, full, [{"filename": "main/provisioning.cpp"}, {"filename": "main/ota.cpp"}])
        metadata.check(self.event, full, [[{"filename": "main/provisioning.cpp"}], [{"filename": "main/ota.cpp"}]])

        # Renovate maintenance PRs remain exempt from manual review stamps
        renovate_live = copy.deepcopy(self.live)
        renovate_live["head"]["ref"] = "renovate/maintenance-node-26.x"
        renovate_live["body"] = "Automated pin update."
        renovate_event = copy.deepcopy(self.event)
        renovate_event["pull_request"]["head"]["ref"] = "renovate/maintenance-node-26.x"
        metadata.check(renovate_event, renovate_live, [{"filename": ".github/workflows/build.yml"}])

        # External fork PRs (including deleted-fork heads) are exempt from internal SHA stamps
        for fork_repo in ({"full_name": "contributor/supramatic-hcp-esp32"}, None):
            fork_live = copy.deepcopy(self.live)
            fork_live["head"]["repo"] = fork_repo
            fork_live["body"] = "External contributor change."
            fork_event = copy.deepcopy(self.event)
            fork_event["pull_request"]["head"]["repo"] = fork_repo
            metadata.check(fork_event, fork_live, [{"filename": "main/provisioning.cpp"}])

        # Fork PRs cannot claim Renovate maintenance auto-merge exemption scope
        fork_renovate = copy.deepcopy(renovate_live)
        fork_renovate["head"]["repo"] = {"full_name": "contributor/supramatic-hcp-esp32"}
        with self.assertRaisesRegex(ValueError, "originate from this repository"):
            metadata.check_renovate_maintenance(fork_renovate)

    def test_fetch_components_check_and_sign_ota_pin_guards(self):
        import shutil
        with tempfile.TemporaryDirectory(prefix="supramatic-pin-guards-") as directory:
            temp_root = Path(directory) / "repo"
            (temp_root / "scripts").mkdir(parents=True)
            shutil.copy2(ROOT / "scripts/fetch-components.py", temp_root / "scripts/fetch-components.py")
            shutil.copy2(ROOT / "dependencies.lock.json", temp_root / "dependencies.lock.json")
            res = subprocess.run(
                ["python3", str(temp_root / "scripts/fetch-components.py"), "--check"],
                capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(res.returncode, 0)
            self.assertFalse((temp_root / ".cache/vendor").exists())

            shutil.copy2(ROOT / "scripts/sign-ota.sh", temp_root / "scripts/sign-ota.sh")
            (temp_root / "esp-matter-toolchain.txt").write_text("release-v1.6_idf_v5.5.5\n", encoding="utf-8")
            outside_key = Path(directory) / "outside-key.pem"
            outside_key.write_text("dummy\n", encoding="utf-8")
            bad_pin = subprocess.run(
                ["bash", str(temp_root / "scripts/sign-ota.sh"), str(outside_key), "dist/out"],
                capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(bad_pin.returncode, 0)
            self.assertIn("invalid esp-matter-toolchain.txt pin", bad_pin.stderr)


class HostTestRunnerContracts(unittest.TestCase):
    def test_host_test_run_compacts_pass_dumps_failure_and_supports_verbose(self):
        lib = ROOT / "scripts/host-test-lib.sh"
        with tempfile.TemporaryDirectory(prefix="supramatic-runner-contract-") as directory:
            tmp = Path(directory)
            passing = tmp / "test-sample-pass.sh"
            passing.write_text(
                "#!/usr/bin/env bash\nset -euo pipefail\n"
                "echo 'noisy stdout tick'\necho 'noisy stderr tick' >&2\n",
                encoding="utf-8",
            )
            passing.chmod(0o755)
            failing = tmp / "test-sample-fail.sh"
            failing.write_text(
                "#!/usr/bin/env bash\nset -euo pipefail\n"
                "echo 'failing stdout context'\necho 'failing stderr detail' >&2\nexit 42\n",
                encoding="utf-8",
            )
            failing.chmod(0o755)

            env = dict(os.environ, TMPDIR=str(tmp), HOST_TEST_LOG_DIR=str(tmp))
            env.pop("SUPRAMATIC_VERBOSE_TESTS", None)

            res_pass = subprocess.run(
                ["bash", "-c", f'source "{lib}" && host_test_run "{passing}"'],
                env=env, capture_output=True, text=True, check=False,
            )
            self.assertEqual(res_pass.returncode, 0, res_pass.stderr)
            self.assertRegex(res_pass.stdout.strip(), r"^PASS test-sample-pass\.sh\s+\(\d+s\)$")
            self.assertEqual(res_pass.stderr, "")
            self.assertNotIn("noisy stdout tick", res_pass.stdout)
            self.assertEqual(list(tmp.glob("supramatic-test-log.*")), [])

            res_fail = subprocess.run(
                ["bash", "-c", f'source "{lib}" && host_test_run "{failing}"'],
                env=env, capture_output=True, text=True, check=False,
            )
            self.assertEqual(res_fail.returncode, 42)
            self.assertRegex(res_fail.stderr, r"^FAIL test-sample-fail\.sh\s+\(exit 42, \d+s\)\n")
            self.assertIn("failing stdout context", res_fail.stderr)
            self.assertIn("failing stderr detail", res_fail.stderr)
            self.assertEqual(list(tmp.glob("supramatic-test-log.*")), [])

            verbose_env = dict(env, SUPRAMATIC_VERBOSE_TESTS="1")
            res_verbose = subprocess.run(
                ["bash", "-c", f'source "{lib}" && host_test_run "{passing}"'],
                env=verbose_env, capture_output=True, text=True, check=False,
            )
            self.assertEqual(res_verbose.returncode, 0)
            self.assertIn("==> test-sample-pass.sh", res_verbose.stdout)
            self.assertIn("noisy stdout tick", res_verbose.stdout)
            self.assertIn("noisy stderr tick", res_verbose.stderr)

            res_verbose_fail = subprocess.run(
                ["bash", "-c", f'source "{lib}" && host_test_run "{failing}"'],
                env=verbose_env, capture_output=True, text=True, check=False,
            )
            self.assertEqual(res_verbose_fail.returncode, 42)
            self.assertIn("failing stdout context", res_verbose_fail.stdout)
            self.assertIn("failing stderr detail", res_verbose_fail.stderr)

    def test_runtime_and_sanitizer_runners_keep_expected_script_coverage(self):
        runtime_text = (ROOT / "scripts/run-runtime-integration-tests.sh").read_text(encoding="utf-8")
        sanitizer_text = (ROOT / "scripts/run-sanitizer-tests.sh").read_text(encoding="utf-8")
        pattern = r'(?m)^host_test_run "\$root/scripts/(test-[^"]+\.sh)"$'
        runtime_scripts = re.findall(pattern, runtime_text)
        sanitizer_scripts = re.findall(pattern, sanitizer_text)
        self.assertGreaterEqual(len(runtime_scripts), 17)
        self.assertEqual(len(runtime_scripts), len(set(runtime_scripts)))
        self.assertIn("export SUPRAMATIC_SANITIZERS=1\n", sanitizer_text)
        expected_sanitizer_scripts = [
            name for name in runtime_scripts if name not in {"test-home-ui.sh", "test-installer.sh"}
        ]
        self.assertEqual(sanitizer_scripts, expected_sanitizer_scripts)
