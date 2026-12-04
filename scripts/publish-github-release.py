#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Create a verified Git tag and GitHub Release from a staged public OTA payload."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import subprocess
import sys


REPO_RE = re.compile(r"^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$")
SHA40_RE = re.compile(r"^[0-9a-f]{40}$")
VERSIONS = runpy.run_path(str(Path(__file__).with_name("ota_version.py")))
public_version = VERSIONS["public_version"]
app_filename = VERSIONS["app_filename"]


def sha256_file(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def _require_regular_file(path: Path, label: str) -> Path:
    if path.is_symlink() or not path.is_file():
        raise ValueError(f"Expected a regular non-symlink file for {label}: {path}")
    return path


def verify_payload(payload_dir: Path, target_sha: str) -> tuple[str, list[Path], dict, dict]:
    if not SHA40_RE.fullmatch(target_sha):
        raise ValueError(f"Target commit SHA must be 40 lowercase hex chars: {target_sha!r}")
    if payload_dir.is_symlink() or not payload_dir.is_dir():
        raise ValueError(f"Payload path must be a real non-symlink directory: {payload_dir}")

    release_path = _require_regular_file(payload_dir / "release.json", "release.json")
    artifact_path = _require_regular_file(payload_dir / "ota-artifact.json", "ota-artifact.json")

    release_info = json.loads(release_path.read_text(encoding="utf-8"))
    artifact_info = json.loads(artifact_path.read_text(encoding="utf-8"))
    if not isinstance(release_info, dict) or not isinstance(artifact_info, dict):
        raise ValueError("Metadata files must be JSON objects")

    version = release_info.get("version")
    public_version(version)
    if release_info.get("git_commit") != target_sha:
        raise ValueError(
            f"release.json git_commit {release_info.get('git_commit')!r} != target {target_sha!r}"
        )
    if artifact_info.get("version") != version:
        raise ValueError(
            f"ota-artifact.json version {artifact_info.get('version')!r} != {version!r}"
        )

    app_name = app_filename(version)
    asset_names = (
        "ota.zip",
        app_name,
        "ota-artifact.json",
        "ota-artifact.sig",
        "release.json",
    )
    assets = [_require_regular_file(payload_dir / name, name) for name in asset_names]

    actual_zip_sha = sha256_file(payload_dir / "ota.zip")
    if actual_zip_sha != release_info.get("ota_zip_sha256"):
        raise ValueError(
            f"ota.zip SHA-256 mismatch: {actual_zip_sha} != {release_info.get('ota_zip_sha256')!r}"
        )

    actual_app_sha = sha256_file(payload_dir / app_name)
    if actual_app_sha != artifact_info.get("sha256"):
        raise ValueError(
            f"{app_name} SHA-256 mismatch: {actual_app_sha} != {artifact_info.get('sha256')!r}"
        )

    return version, assets, release_info, artifact_info


def build_release_notes(
    version: str, target_sha: str, release_info: dict, artifact_info: dict
) -> str:
    app_name = app_filename(version)
    return "\n".join(
        [
            f"Stable firmware release `v{version}` for AtomS3 Lite + A131 (`homekit_matter` / ULP).",
            "",
            f"- **Commit**: `{target_sha}`",
            "- **Web Installer**: https://0bu.github.io/supramatic-hcp-esp32/",
            f"- **`ota.zip` SHA-256**: `{release_info['ota_zip_sha256']}`",
            f"- **`{app_name}` SHA-256**: `{artifact_info['sha256']}`",
        ]
    )


def _run_gh(args: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(["gh", *args], capture_output=True, text=True, check=False)


def _is_not_found(res: subprocess.CompletedProcess[str]) -> bool:
    combined = f"{res.stdout}\n{res.stderr}".lower()
    return "404" in combined or "not found" in combined


def resolve_remote_tag(repo: str, tag: str, target_sha: str) -> bool:
    ref_res = _run_gh(["api", f"repos/{repo}/git/ref/tags/{tag}"])
    if ref_res.returncode != 0:
        if _is_not_found(ref_res):
            return False
        raise RuntimeError(
            f"Failed to query tag {tag} on {repo}: {ref_res.stderr.strip() or ref_res.stdout.strip()}"
        )

    ref_data = json.loads(ref_res.stdout)
    obj = ref_data.get("object") or {}
    obj_type = obj.get("type")
    obj_sha = obj.get("sha")
    if obj_type == "tag":
        tag_res = _run_gh(["api", f"repos/{repo}/git/tags/{obj_sha}"])
        if tag_res.returncode != 0:
            raise RuntimeError(
                f"Failed to dereference annotated tag {tag}: "
                f"{tag_res.stderr.strip() or tag_res.stdout.strip()}"
            )
        tag_data = json.loads(tag_res.stdout)
        tagged = tag_data.get("object") or {}
        if tagged.get("type") != "commit":
            raise ValueError(f"Annotated tag {tag} does not point to a commit")
        resolved_sha = tagged.get("sha")
    elif obj_type == "commit":
        resolved_sha = obj_sha
    else:
        raise ValueError(f"Unexpected tag object type for {tag}: {obj_type!r}")

    if resolved_sha != target_sha:
        raise ValueError(
            f"Existing tag {tag} points to {resolved_sha!r}, expected {target_sha!r}"
        )
    return True


def remote_release_exists(repo: str, tag: str) -> bool:
    res = _run_gh(["release", "view", tag, "--repo", repo])
    if res.returncode == 0:
        return True
    if _is_not_found(res):
        return False
    raise RuntimeError(
        f"Failed to query release {tag} on {repo}: {res.stderr.strip() or res.stdout.strip()}"
    )


def publish(payload_dir: Path, repo: str, target_sha: str, *, dry_run: bool = False) -> int:
    if not REPO_RE.fullmatch(repo):
        raise ValueError(f"Repository must be owner/name: {repo!r}")

    version, assets, release_info, artifact_info = verify_payload(payload_dir, target_sha)
    tag = f"v{version}"
    notes = build_release_notes(version, target_sha, release_info, artifact_info)

    if dry_run:
        print(f"[dry-run] repo={repo} tag={tag} sha={target_sha}")
        for asset in assets:
            print(f"[dry-run] asset={asset}")
        print(notes)
        return 0

    tag_exists = resolve_remote_tag(repo, tag, target_sha)
    release_exists = remote_release_exists(repo, tag)
    if release_exists:
        if not tag_exists:
            raise ValueError(
                f"GitHub Release {tag} already exists without a verified tag at {target_sha}"
            )
        print(f"GitHub Release {tag} already exists for {target_sha}; skipping.")
        return 0

    cmd = [
        "release",
        "create",
        tag,
        *(str(asset) for asset in assets),
        "--repo",
        repo,
        "--title",
        tag,
        "--notes",
        notes,
        "--generate-notes",
        "--verify-tag" if tag_exists else "--target",
    ]
    if not tag_exists:
        cmd.append(target_sha)

    create_res = _run_gh(cmd)
    if create_res.returncode != 0:
        raise RuntimeError(
            f"gh release create failed for {tag}: "
            f"{create_res.stderr.strip() or create_res.stdout.strip()}"
        )
    if create_res.stdout.strip():
        print(create_res.stdout.strip())
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--payload", type=Path, required=True, help="Staged public OTA payload dir")
    parser.add_argument(
        "--repo",
        default=os.environ.get("GITHUB_REPOSITORY", ""),
        help="GitHub repository (owner/name); defaults to GITHUB_REPOSITORY",
    )
    parser.add_argument(
        "--sha",
        default=os.environ.get("GITHUB_SHA", ""),
        help="Expected 40-hex main commit SHA; defaults to GITHUB_SHA",
    )
    parser.add_argument("--dry-run", action="store_true", help="Verify payload and print plan only")
    args = parser.parse_args()
    try:
        return publish(args.payload, args.repo, args.sha, dry_run=args.dry_run)
    except (OSError, ValueError, KeyError, TypeError, RuntimeError, json.JSONDecodeError) as exc:
        print(f"GitHub release publication failed: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
