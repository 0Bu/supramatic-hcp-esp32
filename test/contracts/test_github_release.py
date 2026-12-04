# SPDX-License-Identifier: MIT
"""Contracts for Git tag and GitHub Release creation from staged OTA payloads."""

from __future__ import annotations

import hashlib
import importlib.util
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "publish_github_release", ROOT / "scripts/publish-github-release.py"
)
PUB = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PUB)


def make_payload(directory: Path, *, version: str = "0.7.75", sha: str = "a" * 40) -> Path:
    payload = directory / "ota-download"
    payload.mkdir(parents=True)
    app_name = f"supramatic-hcp-esp32-{version}.bin"
    app_bytes = b"signed-app-image-bytes"
    zip_bytes = b"PK\x05\x06" + b"\x00" * 18
    (payload / app_name).write_bytes(app_bytes)
    (payload / "ota.zip").write_bytes(zip_bytes)
    (payload / "ota-artifact.sig").write_bytes(b"sig-bytes")
    (payload / "ota-artifact.json").write_text(
        json.dumps(
            {
                "version": version,
                "file": app_name,
                "sha256": hashlib.sha256(app_bytes).hexdigest(),
            }
        ),
        encoding="utf-8",
    )
    (payload / "release.json").write_text(
        json.dumps(
            {
                "version": version,
                "git_commit": sha,
                "ota_zip_sha256": hashlib.sha256(zip_bytes).hexdigest(),
            }
        ),
        encoding="utf-8",
    )
    return payload


def gh_result(returncode: int, stdout: str = "", stderr: str = "") -> subprocess.CompletedProcess[str]:
    return subprocess.CompletedProcess(["gh"], returncode, stdout=stdout, stderr=stderr)


class PublishGithubReleaseTests(unittest.TestCase):
    def setUp(self) -> None:
        self.sha = "a" * 40
        self.repo = "owner/supramatic-hcp-esp32"

    def test_rejects_dev_version_mismatches_missing_and_symlinks(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            dev_dir = make_payload(root / "dev", version="0.7.75-dev", sha=self.sha)
            with self.assertRaisesRegex(ValueError, "stable firmware version"):
                PUB.verify_payload(dev_dir, self.sha)

            bad_sha_dir = make_payload(root / "bad_sha", sha=self.sha)
            with self.assertRaisesRegex(ValueError, "git_commit"):
                PUB.verify_payload(bad_sha_dir, "b" * 40)

            bad_zip_dir = make_payload(root / "bad_zip", sha=self.sha)
            (bad_zip_dir / "ota.zip").write_bytes(b"tampered")
            with self.assertRaisesRegex(ValueError, "ota.zip SHA-256 mismatch"):
                PUB.verify_payload(bad_zip_dir, self.sha)

            bad_app_dir = make_payload(root / "bad_app", sha=self.sha)
            (bad_app_dir / "supramatic-hcp-esp32-0.7.75.bin").write_bytes(b"tampered")
            with self.assertRaisesRegex(ValueError, "supramatic-hcp-esp32-0.7.75.bin SHA-256 mismatch"):
                PUB.verify_payload(bad_app_dir, self.sha)

            missing_dir = make_payload(root / "missing", sha=self.sha)
            (missing_dir / "ota-artifact.sig").unlink()
            with self.assertRaisesRegex(ValueError, "regular non-symlink file"):
                PUB.verify_payload(missing_dir, self.sha)

            symlink_dir = make_payload(root / "symlink", sha=self.sha)
            sig = symlink_dir / "ota-artifact.sig"
            target = root / "external.sig"
            target.write_bytes(b"sig")
            sig.unlink()
            sig.symlink_to(target)
            with self.assertRaisesRegex(ValueError, "regular non-symlink file"):
                PUB.verify_payload(symlink_dir, self.sha)

    def test_creates_new_tag_and_release_when_absent(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            payload = make_payload(Path(tmp), sha=self.sha)
            calls: list[list[str]] = []

            def fake_gh(args: list[str]) -> subprocess.CompletedProcess[str]:
                calls.append(args)
                if args[:2] == ["api", f"repos/{self.repo}/git/ref/tags/v0.7.75"]:
                    return gh_result(1, stderr="gh: Not Found (HTTP 404)")
                if args[:3] == ["release", "view", "v0.7.75"]:
                    return gh_result(1, stderr="release not found")
                if args[:3] == ["release", "create", "v0.7.75"]:
                    return gh_result(0, stdout="https://github.com/owner/supramatic-hcp-esp32/releases/tag/v0.7.75\n")
                raise AssertionError(f"unexpected gh args: {args}")

            with patch.object(PUB, "_run_gh", side_effect=fake_gh):
                rc = PUB.publish(payload, self.repo, self.sha)

            self.assertEqual(rc, 0)
            self.assertEqual(len(calls), 3)
            create_cmd = calls[2]
            self.assertIn("--generate-notes", create_cmd)
            self.assertIn("--target", create_cmd)
            self.assertIn(self.sha, create_cmd)
            self.assertNotIn("--verify-tag", create_cmd)
            for name in (
                "ota.zip",
                "supramatic-hcp-esp32-0.7.75.bin",
                "ota-artifact.json",
                "ota-artifact.sig",
                "release.json",
            ):
                self.assertIn(str(payload / name), create_cmd)

    def test_uses_verify_tag_for_existing_lightweight_and_annotated_matching_tags(self) -> None:
        for obj_type in ("commit", "tag"):
            with self.subTest(obj_type=obj_type), tempfile.TemporaryDirectory() as tmp:
                payload = make_payload(Path(tmp), sha=self.sha)
                calls: list[list[str]] = []

                def fake_gh(args: list[str]) -> subprocess.CompletedProcess[str]:
                    calls.append(args)
                    if args[:2] == ["api", f"repos/{self.repo}/git/ref/tags/v0.7.75"]:
                        tag_sha = "c" * 40 if obj_type == "tag" else self.sha
                        return gh_result(0, stdout=json.dumps({"object": {"type": obj_type, "sha": tag_sha}}))
                    if args[:2] == ["api", f"repos/{self.repo}/git/tags/{'c' * 40}"]:
                        return gh_result(0, stdout=json.dumps({"object": {"type": "commit", "sha": self.sha}}))
                    if args[:3] == ["release", "view", "v0.7.75"]:
                        return gh_result(1, stderr="release not found")
                    if args[:3] == ["release", "create", "v0.7.75"]:
                        return gh_result(0)
                    raise AssertionError(f"unexpected gh args: {args}")

                with patch.object(PUB, "_run_gh", side_effect=fake_gh):
                    rc = PUB.publish(payload, self.repo, self.sha)

                self.assertEqual(rc, 0)
                create_cmd = calls[-1]
                self.assertIn("--verify-tag", create_cmd)
                self.assertNotIn("--target", create_cmd)

    def test_idempotent_when_matching_tag_and_release_exist(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            payload = make_payload(Path(tmp), sha=self.sha)
            calls: list[list[str]] = []

            def fake_gh(args: list[str]) -> subprocess.CompletedProcess[str]:
                calls.append(args)
                if args[:2] == ["api", f"repos/{self.repo}/git/ref/tags/v0.7.75"]:
                    return gh_result(0, stdout=json.dumps({"object": {"type": "commit", "sha": self.sha}}))
                if args[:3] == ["release", "view", "v0.7.75"]:
                    return gh_result(0, stdout="v0.7.75")
                raise AssertionError(f"unexpected gh args: {args}")

            with patch.object(PUB, "_run_gh", side_effect=fake_gh):
                rc = PUB.publish(payload, self.repo, self.sha)

            self.assertEqual(rc, 0)
            self.assertEqual(len(calls), 2)

    def test_rejects_existing_tag_pointing_to_other_commit(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            payload = make_payload(Path(tmp), sha=self.sha)

            def fake_gh(args: list[str]) -> subprocess.CompletedProcess[str]:
                if args[:2] == ["api", f"repos/{self.repo}/git/ref/tags/v0.7.75"]:
                    return gh_result(0, stdout=json.dumps({"object": {"type": "commit", "sha": "b" * 40}}))
                raise AssertionError(f"unexpected gh args: {args}")

            with patch.object(PUB, "_run_gh", side_effect=fake_gh):
                with self.assertRaisesRegex(ValueError, "Existing tag v0.7.75 points to"):
                    PUB.publish(payload, self.repo, self.sha)

    def test_dry_run_skips_gh_calls(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            payload = make_payload(Path(tmp), sha=self.sha)
            with patch.object(PUB, "_run_gh", side_effect=AssertionError("must not call gh")):
                rc = PUB.publish(payload, self.repo, self.sha, dry_run=True)
            self.assertEqual(rc, 0)


if __name__ == "__main__":
    unittest.main()
