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
import urllib.parse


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


def remote_assets_for(payload: Path, *, version: str = "0.7.75", include_digest: bool = True) -> list[dict]:
    names = (
        "ota.zip",
        f"supramatic-hcp-esp32-{version}.bin",
        "ota-artifact.json",
        "ota-artifact.sig",
        "release.json",
    )
    items: list[dict] = []
    for idx, name in enumerate(names, start=101):
        data = (payload / name).read_bytes()
        entry = {
            "id": idx,
            "name": name,
            "size": len(data),
            "state": "uploaded",
        }
        if include_digest:
            entry["digest"] = f"sha256:{hashlib.sha256(data).hexdigest()}"
        items.append(entry)
    return items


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
            created = False

            def fake_gh(args: list[str]) -> subprocess.CompletedProcess[str]:
                nonlocal created
                calls.append(args)
                if args[:2] == ["api", f"repos/{self.repo}/git/ref/tags/v0.7.75"]:
                    if not created:
                        return gh_result(1, stderr="gh: Not Found (HTTP 404)")
                    return gh_result(0, stdout=json.dumps({"object": {"type": "commit", "sha": self.sha}}))
                if args == ["api", "--paginate", "--slurp", f"repos/{self.repo}/releases?per_page=100"]:
                    if not created:
                        return gh_result(0, stdout="[]")
                    return gh_result(
                        0,
                        stdout=json.dumps(
                            [
                                [
                                    {
                                        "id": 42,
                                        "tag_name": "v0.7.75",
                                        "draft": False,
                                        "target_commitish": self.sha,
                                        "assets": remote_assets_for(payload),
                                    }
                                ]
                            ]
                        ),
                    )
                if args[:3] == ["release", "create", "v0.7.75"]:
                    created = True
                    return gh_result(0, stdout="https://github.com/owner/supramatic-hcp-esp32/releases/tag/v0.7.75\n")
                raise AssertionError(f"unexpected gh args: {args}")

            with patch.object(PUB, "_run_gh", side_effect=fake_gh):
                rc = PUB.publish(payload, self.repo, self.sha)

            self.assertEqual(rc, 0)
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
                created = False

                def fake_gh(args: list[str]) -> subprocess.CompletedProcess[str]:
                    nonlocal created
                    calls.append(args)
                    if args[:2] == ["api", f"repos/{self.repo}/git/ref/tags/v0.7.75"]:
                        tag_sha = "c" * 40 if obj_type == "tag" else self.sha
                        return gh_result(0, stdout=json.dumps({"object": {"type": obj_type, "sha": tag_sha}}))
                    if args[:2] == ["api", f"repos/{self.repo}/git/tags/{'c' * 40}"]:
                        return gh_result(0, stdout=json.dumps({"object": {"type": "commit", "sha": self.sha}}))
                    if args == ["api", "--paginate", "--slurp", f"repos/{self.repo}/releases?per_page=100"]:
                        if not created:
                            return gh_result(0, stdout="[]")
                        return gh_result(
                            0,
                            stdout=json.dumps(
                                [
                                    {
                                        "id": 55,
                                        "tag_name": "v0.7.75",
                                        "draft": False,
                                        "target_commitish": self.sha,
                                        "assets": remote_assets_for(payload),
                                    }
                                ]
                            ),
                        )
                    if args[:3] == ["release", "create", "v0.7.75"]:
                        created = True
                        return gh_result(0)
                    raise AssertionError(f"unexpected gh args: {args}")

                with patch.object(PUB, "_run_gh", side_effect=fake_gh):
                    rc = PUB.publish(payload, self.repo, self.sha)

                self.assertEqual(rc, 0)
                create_cmd = next(cmd for cmd in calls if cmd[:2] == ["release", "create"])
                self.assertIn("--verify-tag", create_cmd)
                self.assertNotIn("--target", create_cmd)

    def test_idempotent_only_when_published_and_all_asset_identities_match(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            payload = make_payload(Path(tmp), sha=self.sha)
            calls: list[list[str]] = []

            def fake_gh(args: list[str]) -> subprocess.CompletedProcess[str]:
                calls.append(args)
                if args[:2] == ["api", f"repos/{self.repo}/git/ref/tags/v0.7.75"]:
                    return gh_result(0, stdout=json.dumps({"object": {"type": "commit", "sha": self.sha}}))
                if args == ["api", "--paginate", "--slurp", f"repos/{self.repo}/releases?per_page=100"]:
                    return gh_result(
                        0,
                        stdout=json.dumps(
                            [
                                {
                                    "id": 77,
                                    "tag_name": "v0.7.75",
                                    "draft": False,
                                    "target_commitish": self.sha,
                                    "assets": remote_assets_for(payload),
                                }
                            ]
                        ),
                    )
                raise AssertionError(f"unexpected gh args: {args}")

            with patch.object(PUB, "_run_gh", side_effect=fake_gh):
                rc = PUB.publish(payload, self.repo, self.sha)

            self.assertEqual(rc, 0)
            self.assertEqual(len(calls), 2)

    def test_resumes_draft_release_with_missing_and_corrupt_assets(self) -> None:
        for include_upload_url in (True, False):
            with self.subTest(include_upload_url=include_upload_url), tempfile.TemporaryDirectory() as tmp:
                payload = make_payload(Path(tmp), sha=self.sha)
                complete_assets = remote_assets_for(payload)
                expected_base = f"https://uploads.github.com/repos/{self.repo}/releases/88/assets"
                state = {
                    "tag_exists": False,
                    "draft": True,
                    "assets": [
                        complete_assets[0],
                        {**complete_assets[1], "digest": f"sha256:{'0' * 64}"},
                        {"id": 999, "name": "stale.tmp", "size": 5, "state": "starter"},
                    ],
                }
                calls: list[list[str]] = []

                def fake_gh(args: list[str]) -> subprocess.CompletedProcess[str]:
                    calls.append(args)
                    if args[:2] == ["release", "upload"]:
                        raise AssertionError(
                            f"untagged draft resume must not rely on tag-based gh release upload: {args}"
                        )
                    if args[:2] == ["api", f"repos/{self.repo}/git/ref/tags/v0.7.75"]:
                        if not state["tag_exists"]:
                            return gh_result(1, stderr="gh: Not Found (HTTP 404)")
                        return gh_result(
                            0, stdout=json.dumps({"object": {"type": "commit", "sha": self.sha}})
                        )
                    if args == ["api", "--paginate", "--slurp", f"repos/{self.repo}/releases?per_page=100"]:
                        release_obj = {
                            "id": 88,
                            "tag_name": "v0.7.75",
                            "draft": state["draft"],
                            "target_commitish": self.sha,
                            "assets": state["assets"],
                        }
                        if include_upload_url:
                            release_obj["upload_url"] = f"{expected_base}{{?name,label}}"
                        return gh_result(0, stdout=json.dumps([release_obj]))
                    if args[:3] == ["api", "--method", "DELETE"]:
                        deleted_id = int(args[3].rsplit("/", 1)[1])
                        state["assets"] = [a for a in state["assets"] if a["id"] != deleted_id]
                        return gh_result(0)
                    if args[:3] == ["api", "--method", "POST"]:
                        self.assertTrue(state["draft"], "missing assets must upload before publishing draft")
                        self.assertEqual(len(state["assets"]), 1 + sum(1 for c in calls[:-1] if c[:3] == ["api", "--method", "POST"]))
                        self.assertIn("Accept: application/vnd.github+json", args)
                        self.assertIn("Content-Type: application/octet-stream", args)
                        url = next(arg for arg in args if arg.startswith("https://"))
                        parsed = urllib.parse.urlsplit(url)
                        self.assertEqual(
                            f"{parsed.scheme}://{parsed.netloc}{parsed.path}", expected_base
                        )
                        params = dict(urllib.parse.parse_qsl(parsed.query))
                        uploaded_name = params["name"]
                        input_idx = args.index("--input")
                        self.assertEqual(args[input_idx + 1], str(payload / uploaded_name))
                        self.assertFalse(
                            any(a["name"] == uploaded_name for a in state["assets"]),
                            f"corrupt asset {uploaded_name} should have been deleted before upload",
                        )
                        match = next(item for item in complete_assets if item["name"] == uploaded_name)
                        state["assets"].append(match)
                        return gh_result(0, stdout=json.dumps(match))
                    if args[:4] == ["api", "--method", "PATCH", f"repos/{self.repo}/releases/88"]:
                        self.assertIn("draft=false", args)
                        state["draft"] = False
                        state["tag_exists"] = True
                        return gh_result(0)
                    raise AssertionError(f"unexpected gh args: {args}")

                with patch.object(PUB, "_run_gh", side_effect=fake_gh):
                    rc = PUB.publish(payload, self.repo, self.sha)

                self.assertEqual(rc, 0)
                delete_calls = [c for c in calls if c[:3] == ["api", "--method", "DELETE"]]
                self.assertEqual(len(delete_calls), 2)
                upload_calls = [c for c in calls if c[:3] == ["api", "--method", "POST"]]
                self.assertEqual(len(upload_calls), 4)
                uploaded_files = {c[c.index("--input") + 1] for c in upload_calls}
                self.assertEqual(
                    uploaded_files,
                    {
                        str(payload / "supramatic-hcp-esp32-0.7.75.bin"),
                        str(payload / "ota-artifact.json"),
                        str(payload / "ota-artifact.sig"),
                        str(payload / "release.json"),
                    },
                )
                self.assertNotIn(str(payload / "ota.zip"), uploaded_files)
                self.assertFalse(any(c[:2] == ["release", "upload"] for c in calls))

    def test_resumes_published_release_missing_asset_via_upload_url_and_validates_endpoints(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            payload = make_payload(Path(tmp), sha=self.sha)
            complete_assets = remote_assets_for(payload)
            custom_base = f"https://uploads.ghes.example.com/api/uploads/repos/{self.repo}/releases/77/assets"
            state = {
                "assets": [
                    complete_assets[0],
                    complete_assets[1],
                    complete_assets[2],
                    {**complete_assets[3], "size": 1},
                ],
            }
            calls: list[list[str]] = []

            def fake_gh(args: list[str]) -> subprocess.CompletedProcess[str]:
                calls.append(args)
                if args[:2] == ["api", f"repos/{self.repo}/git/ref/tags/v0.7.75"]:
                    return gh_result(0, stdout=json.dumps({"object": {"type": "commit", "sha": self.sha}}))
                if args == ["api", "--paginate", "--slurp", f"repos/{self.repo}/releases?per_page=100"]:
                    return gh_result(
                        0,
                        stdout=json.dumps(
                            [
                                {
                                    "id": 77,
                                    "tag_name": "v0.7.75",
                                    "draft": False,
                                    "target_commitish": self.sha,
                                    "upload_url": f"{custom_base}{{?name,label}}",
                                    "assets": state["assets"],
                                }
                            ]
                        ),
                    )
                if args[:3] == ["api", "--method", "DELETE"]:
                    deleted_id = int(args[3].rsplit("/", 1)[1])
                    state["assets"] = [a for a in state["assets"] if a["id"] != deleted_id]
                    return gh_result(0)
                if args[:3] == ["api", "--method", "POST"]:
                    url = next(arg for arg in args if arg.startswith("https://"))
                    parsed = urllib.parse.urlsplit(url)
                    self.assertEqual(f"{parsed.scheme}://{parsed.netloc}{parsed.path}", custom_base)
                    uploaded_name = dict(urllib.parse.parse_qsl(parsed.query))["name"]
                    match = next(item for item in complete_assets if item["name"] == uploaded_name)
                    state["assets"].append(match)
                    return gh_result(0, stdout=json.dumps(match))
                raise AssertionError(f"unexpected gh args: {args}")

            with patch.object(PUB, "_run_gh", side_effect=fake_gh):
                self.assertEqual(PUB.publish(payload, self.repo, self.sha), 0)

            self.assertEqual(len([c for c in calls if c[:3] == ["api", "--method", "DELETE"]]), 1)
            self.assertEqual(len([c for c in calls if c[:3] == ["api", "--method", "POST"]]), 2)
            self.assertFalse(any(c[:3] == ["api", "--method", "PATCH"] for c in calls))

            # Validate upload_url / id edge cases and failure before destructive DELETE.
            self.assertEqual(
                PUB._release_upload_base_url(
                    self.repo, {"id": 77, "upload_url": f"{custom_base}{{?name,label}}"}, "v0.7.75"
                ),
                custom_base,
            )
            self.assertEqual(
                PUB._release_upload_base_url(self.repo, {"id": 88}, "v0.7.75"),
                f"https://uploads.github.com/repos/{self.repo}/releases/88/assets",
            )
            for bad_url in (
                "http://uploads.github.com/repos/owner/supramatic-hcp-esp32/releases/88/assets",
                "https://uploads.github.com/repos/other/repo/releases/88/assets",
                "https://uploads.github.com/repos/owner/supramatic-hcp-esp32/releases/77/assets",
                "https://uploads.github.com/repos/owner/supramatic-hcp-esp32/releases/abc/assets",
                "https://uploads.github.com/repos/owner/supramatic-hcp-esp32/releases/88/foo/../assets",
                # Built dynamically so check-publication.py does not flag synthetic userinfo.
                "https://" + "user" + ":" + "pass" + "@" + "uploads.github.com/repos/owner/supramatic-hcp-esp32/releases/88/assets",
                "https://uploads.github.com/repos/owner/supramatic-hcp-esp32/releases/88/assets?extra=1",
                "https://uploads.github.com/repos/owner/supramatic-hcp-esp32/releases/88/other",
                "https://uploads.github.com/repos/owner/supramatic-hcp-esp32/releases/88/assets{?name",
                12345,
            ):
                with self.assertRaisesRegex(ValueError, "invalid upload_url"):
                    PUB._release_upload_base_url(self.repo, {"id": 88, "upload_url": bad_url}, "v0.7.75")
            for bad_id in (None, True, 0, -1, "88"):
                with self.assertRaisesRegex(RuntimeError, "missing upload_url and numeric id"):
                    PUB._release_upload_base_url(self.repo, {"id": bad_id}, "v0.7.75")

            # Upload API failure and incomplete 'starter' upload response surface clearly.
            with patch.object(PUB, "_run_gh", return_value=gh_result(1, stderr="HTTP 502 Bad Gateway")):
                with self.assertRaisesRegex(RuntimeError, "Failed to upload release asset 'ota.zip'"):
                    PUB._upload_release_asset(custom_base, payload / "ota.zip", "v0.7.75")
            with patch.object(
                PUB,
                "_run_gh",
                return_value=gh_result(
                    0, stdout=json.dumps({"id": 500, "name": "ota.zip", "state": "starter"})
                ),
            ):
                with self.assertRaisesRegex(RuntimeError, "did not complete"):
                    PUB._upload_release_asset(custom_base, payload / "ota.zip", "v0.7.75")

            # Boolean asset size (True == 1 in Python) must be treated as corrupt, not valid.
            one_byte = b"x"
            one_byte_sha = hashlib.sha256(one_byte).hexdigest()
            missing_bool, bad_bool = PUB.inspect_release_assets(
                self.repo,
                {
                    "assets": [
                        {
                            "id": 501,
                            "name": "release.json",
                            "size": True,
                            "state": "uploaded",
                            "digest": f"sha256:{one_byte_sha}",
                        }
                    ]
                },
                {"release.json": (1, one_byte_sha)},
            )
            self.assertEqual(missing_bool, ["release.json"])
            self.assertEqual(len(bad_bool), 1)

            # Invalid upload_url or bad asset without id fails BEFORE deleting any existing asset.
            delete_attempted = False

            def fake_bad_upload_url(args: list[str]) -> subprocess.CompletedProcess[str]:
                nonlocal delete_attempted
                if args[:2] == ["api", f"repos/{self.repo}/git/ref/tags/v0.7.75"]:
                    return gh_result(1, stderr="gh: Not Found (HTTP 404)")
                if args == ["api", "--paginate", "--slurp", f"repos/{self.repo}/releases?per_page=100"]:
                    return gh_result(
                        0,
                        stdout=json.dumps(
                            [
                                {
                                    "id": 88,
                                    "tag_name": "v0.7.75",
                                    "draft": True,
                                    "target_commitish": self.sha,
                                    "upload_url": "http://insecure.example/assets",
                                    "assets": [{"id": 999, "name": "stale.tmp", "size": 5, "state": "starter"}],
                                }
                            ]
                        ),
                    )
                if args[:3] == ["api", "--method", "DELETE"]:
                    delete_attempted = True
                    return gh_result(0)
                raise AssertionError(f"unexpected gh args: {args}")

            with patch.object(PUB, "_run_gh", side_effect=fake_bad_upload_url):
                with self.assertRaisesRegex(ValueError, "invalid upload_url"):
                    PUB.publish(payload, self.repo, self.sha)
            self.assertFalse(delete_attempted)

            def fake_missing_bad_asset_id(args: list[str]) -> subprocess.CompletedProcess[str]:
                nonlocal delete_attempted
                if args[:2] == ["api", f"repos/{self.repo}/git/ref/tags/v0.7.75"]:
                    return gh_result(1, stderr="gh: Not Found (HTTP 404)")
                if args == ["api", "--paginate", "--slurp", f"repos/{self.repo}/releases?per_page=100"]:
                    return gh_result(
                        0,
                        stdout=json.dumps(
                            [
                                {
                                    "id": 88,
                                    "tag_name": "v0.7.75",
                                    "draft": True,
                                    "target_commitish": self.sha,
                                    "assets": [
                                        {"id": 999, "name": "stale1.tmp", "size": 5, "state": "starter"},
                                        {"name": "stale2.tmp", "size": 5, "state": "starter"},
                                    ],
                                }
                            ]
                        ),
                    )
                if args[:3] == ["api", "--method", "DELETE"]:
                    delete_attempted = True
                    return gh_result(0)
                raise AssertionError(f"unexpected gh args: {args}")

            with patch.object(PUB, "_run_gh", side_effect=fake_missing_bad_asset_id):
                with self.assertRaisesRegex(RuntimeError, "Cannot remove invalid asset without id"):
                    PUB.publish(payload, self.repo, self.sha)
            self.assertFalse(delete_attempted)

    def test_verifies_asset_bytes_when_api_omits_digest(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            payload = make_payload(Path(tmp), sha=self.sha)
            assets = remote_assets_for(payload, include_digest=False)
            by_id = {asset["id"]: (payload / asset["name"]).read_bytes() for asset in assets}

            def fake_gh(args: list[str]) -> subprocess.CompletedProcess[str]:
                if args[:2] == ["api", f"repos/{self.repo}/git/ref/tags/v0.7.75"]:
                    return gh_result(0, stdout=json.dumps({"object": {"type": "commit", "sha": self.sha}}))
                if args == ["api", "--paginate", "--slurp", f"repos/{self.repo}/releases?per_page=100"]:
                    return gh_result(
                        0,
                        stdout=json.dumps(
                            [{"id": 91, "tag_name": "v0.7.75", "draft": False, "target_commitish": self.sha, "assets": assets}]
                        ),
                    )
                raise AssertionError(f"unexpected gh args: {args}")

            def fake_gh_bytes(args: list[str]) -> subprocess.CompletedProcess[bytes]:
                asset_id = int(args[-1].rsplit("/", 1)[1])
                return subprocess.CompletedProcess(["gh"], 0, stdout=by_id[asset_id], stderr=b"")

            with patch.object(PUB, "_run_gh", side_effect=fake_gh), patch.object(PUB, "_run_gh_bytes", side_effect=fake_gh_bytes):
                self.assertEqual(PUB.publish(payload, self.repo, self.sha), 0)

            # Empty-string digest falls back to octet-stream verification; non-hex digest is rejected.
            empty_digest_assets = [{**asset, "digest": ""} for asset in assets]
            with patch.object(PUB, "_run_gh_bytes", side_effect=fake_gh_bytes):
                missing, bad = PUB.inspect_release_assets(
                    self.repo,
                    {"assets": empty_digest_assets},
                    PUB.expected_asset_identities([payload / a["name"] for a in assets]),
                )
                self.assertEqual(missing, [])
                self.assertEqual(bad, [])
            with self.assertRaisesRegex(ValueError, "Unexpected asset digest format"):
                PUB._asset_sha256(self.repo, {"name": "ota.zip", "id": 1, "digest": "sha256:" + "z" * 64})

    def test_rejects_draft_targeting_wrong_commit_and_post_create_incomplete_release(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            payload = make_payload(Path(tmp), sha=self.sha)

            def fake_bad_draft(args: list[str]) -> subprocess.CompletedProcess[str]:
                if args[:2] == ["api", f"repos/{self.repo}/git/ref/tags/v0.7.75"]:
                    return gh_result(1, stderr="gh: Not Found (HTTP 404)")
                if args == ["api", "--paginate", "--slurp", f"repos/{self.repo}/releases?per_page=100"]:
                    return gh_result(
                        0,
                        stdout=json.dumps(
                            [{"id": 92, "tag_name": "v0.7.75", "draft": True, "target_commitish": "b" * 40, "assets": []}]
                        ),
                    )
                raise AssertionError(f"unexpected gh args: {args}")

            with patch.object(PUB, "_run_gh", side_effect=fake_bad_draft):
                with self.assertRaisesRegex(ValueError, "Draft GitHub Release v0.7.75 targets"):
                    PUB.publish(payload, self.repo, self.sha)

            def fake_bad_draft_with_tag(args: list[str]) -> subprocess.CompletedProcess[str]:
                if args[:2] == ["api", f"repos/{self.repo}/git/ref/tags/v0.7.75"]:
                    return gh_result(0, stdout=json.dumps({"object": {"type": "commit", "sha": self.sha}}))
                if args == ["api", "--paginate", "--slurp", f"repos/{self.repo}/releases?per_page=100"]:
                    return gh_result(
                        0,
                        stdout=json.dumps(
                            [{"id": 94, "tag_name": "v0.7.75", "draft": True, "target_commitish": "b" * 40, "assets": []}]
                        ),
                    )
                raise AssertionError(f"unexpected gh args: {args}")

            with patch.object(PUB, "_run_gh", side_effect=fake_bad_draft_with_tag):
                with self.assertRaisesRegex(ValueError, "Draft GitHub Release v0.7.75 targets"):
                    PUB.publish(payload, self.repo, self.sha)

            # Simulate gh release create returning 0 while leaving a draft release with missing assets.
            created = False

            def fake_incomplete_create(args: list[str]) -> subprocess.CompletedProcess[str]:
                nonlocal created
                if args[:2] == ["api", f"repos/{self.repo}/git/ref/tags/v0.7.75"]:
                    if not created:
                        return gh_result(1, stderr="gh: Not Found (HTTP 404)")
                    return gh_result(0, stdout=json.dumps({"object": {"type": "commit", "sha": self.sha}}))
                if args == ["api", "--paginate", "--slurp", f"repos/{self.repo}/releases?per_page=100"]:
                    if not created:
                        return gh_result(0, stdout="[]")
                    return gh_result(
                        0,
                        stdout=json.dumps(
                            [{"id": 93, "tag_name": "v0.7.75", "draft": True, "target_commitish": self.sha, "assets": []}]
                        ),
                    )
                if args[:3] == ["release", "create", "v0.7.75"]:
                    created = True
                    return gh_result(0)
                raise AssertionError(f"unexpected gh args: {args}")

            with patch.object(PUB, "_run_gh", side_effect=fake_incomplete_create):
                with self.assertRaisesRegex(RuntimeError, "still a draft after publication"):
                    PUB.publish(payload, self.repo, self.sha)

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
