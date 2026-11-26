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
        self.assertEqual(actual.strip(), f"espressif/idf:{pin}")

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
            subprocess.run(["bash", str(ROOT / "scripts/idf-docker.sh"), "idf.py", "a spaced argument"],
                           env=env, check=True, capture_output=True, text=True)
            arguments = output.read_text().splitlines()
            image = subprocess.check_output(["bash", str(ROOT / "scripts/idf-version.sh"), "--image"], text=True).strip()
            self.assertEqual(arguments[arguments.index("--cpus") + 1], "1.5")
            self.assertEqual(arguments[arguments.index("--memory") + 1], "1800m")
            self.assertIn("IDF_CCACHE_ENABLE=0", arguments)
            self.assertIn("CCACHE_DISABLE=1", arguments)
            self.assertEqual(arguments[-3:], [image, "idf.py", "a spaced argument"])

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

    def test_no_publish_or_secret_in_build_workflow(self):
        text = (ROOT / ".github/workflows/build.yml").read_text()
        self.assertNotIn("secrets.", text)
        self.assertNotRegex(text, r"(?m)^\s+(?:contents|pages|packages|actions): write\s*$")
        self.assertNotIn("pull_request_target:", text)
        compile_job, bridge_and_build = text.split("  compile_esp32s3:\n")[1].split("  compile_ulp_bridge:\n")
        bridge_job, required_job = bridge_and_build.split("  build:\n")
        self.assertNotIn("needs:", compile_job)
        self.assertNotIn("needs:", bridge_job)
        self.assertIn("scripts/idf-docker.sh scripts/ci-build-all.sh", compile_job)
        self.assertIn("scripts/matter-docker.sh scripts/ci-build-all.sh homekit_matter", compile_job)
        self.assertIn("scripts/ci-build-ulp-bridge.sh", bridge_job)
        self.assertIn("needs: [mechanical_gates, compile_esp32s3, compile_ulp_bridge]", required_job)
        self.assertIn("if: always()", required_job)
        for variable in ("MECHANICAL_RESULT", "COMPILE_RESULT", "BRIDGE_RESULT"):
            self.assertIn(f'test "${variable}" = success', required_job)
        self.assertLess(text.index("run: python3 scripts/fetch-components.py\n"),
                        text.index("run: scripts/run-contract-tests.sh"))

    def test_actions_are_commit_pinned(self):
        for path in sorted((ROOT / ".github/workflows").glob("*.yml")):
            for action in re.findall(r"(?m)^\s*(?:-\s*)?uses:\s*([^\s#]+)", path.read_text()):
                self.assertRegex(action, r"^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+@[0-9a-f]{40}$")

    def test_pr_policy_uses_base_only(self):
        text = (ROOT / ".github/workflows/pr-policy.yml").read_text()
        self.assertIn("pull_request_target:", text)
        self.assertIn("ref: ${{ github.event.pull_request.base.sha }}", text)
        self.assertNotIn("ref: ${{ github.event.pull_request.head", text)
        self.assertIn("python3 .trusted-policy/scripts/check-pr-metadata.py", text)
        self.assertNotIn("secrets.", text)


class MetadataContracts(unittest.TestCase):
    def setUp(self):
        self.live = {
            "number": 1,
            "state": "open",
            "base": {"repo": {"full_name": "owner/supramatic-hcp-esp32"}, "ref": "main", "sha": "a" * 40},
            "head": {"sha": "b" * 40},
            "title": "Add bounded HCP responder",
            "body": "Local tests only.",
        }
        self.event = {"repository": {"full_name": "owner/supramatic-hcp-esp32"}, "pull_request": copy.deepcopy(self.live)}

    def test_current_metadata(self):
        metadata.check(self.event, self.live)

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
