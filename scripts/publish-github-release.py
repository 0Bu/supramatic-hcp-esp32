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
import urllib.parse


REPO_RE = re.compile(r"^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$")
SHA40_RE = re.compile(r"^[0-9a-f]{40}$")
SHA256_RE = re.compile(r"^[0-9a-fA-F]{64}$")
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


def _run_gh_bytes(args: list[str]) -> subprocess.CompletedProcess[bytes]:
    return subprocess.run(["gh", *args], capture_output=True, check=False)


def _is_not_found(res: subprocess.CompletedProcess[str]) -> bool:
    combined = f"{res.stdout}\n{res.stderr}".lower()
    return "404" in combined or "not found" in combined


def expected_asset_identities(assets: list[Path]) -> dict[str, tuple[int, str]]:
    return {asset.name: (asset.stat().st_size, sha256_file(asset)) for asset in assets}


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


def find_remote_release(repo: str, tag: str) -> dict | None:
    res = _run_gh(["api", "--paginate", "--slurp", f"repos/{repo}/releases?per_page=100"])
    if res.returncode != 0:
        raise RuntimeError(
            f"Failed to list releases on {repo}: {res.stderr.strip() or res.stdout.strip()}"
        )
    raw = json.loads(res.stdout or "[]")
    releases: list[dict] = []
    if isinstance(raw, list):
        for item in raw:
            if isinstance(item, list):
                releases.extend(entry for entry in item if isinstance(entry, dict))
            elif isinstance(item, dict):
                releases.append(item)
    matches = [entry for entry in releases if entry.get("tag_name") == tag]
    if len(matches) > 1:
        raise ValueError(f"Multiple GitHub Releases found for {tag} on {repo}")
    return matches[0] if matches else None


def _is_positive_int(value: object) -> bool:
    return isinstance(value, int) and not isinstance(value, bool) and value > 0


def _asset_sha256(repo: str, asset: dict) -> str:
    digest = asset.get("digest")
    if isinstance(digest, str) and digest:
        if digest.startswith("sha256:") and SHA256_RE.fullmatch(digest[7:]):
            return digest[7:].lower()
        raise ValueError(f"Unexpected asset digest format for {asset.get('name')!r}: {digest!r}")
    asset_id = asset.get("id")
    if not _is_positive_int(asset_id):
        raise ValueError(f"Release asset {asset.get('name')!r} is missing both digest and id")
    res = _run_gh_bytes(
        ["api", "-H", "Accept: application/octet-stream", f"repos/{repo}/releases/assets/{asset_id}"]
    )
    if res.returncode != 0:
        detail = res.stderr.decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"Failed to verify release asset {asset.get('name')!r}: {detail}")
    return hashlib.sha256(res.stdout).hexdigest()


def _release_upload_base_url(repo: str, release: dict, tag: str) -> str:
    release_id = release.get("id")
    if release_id is not None and not _is_positive_int(release_id):
        if not release.get("upload_url"):
            raise RuntimeError(f"GitHub Release {tag} is missing upload_url and numeric id")
        raise ValueError(f"GitHub Release {tag} has invalid numeric id: {release_id!r}")
    raw_upload_url = release.get("upload_url")
    if raw_upload_url is not None and raw_upload_url != "":
        if not isinstance(raw_upload_url, str):
            raise ValueError(f"GitHub Release {tag} has invalid upload_url: {raw_upload_url!r}")
        base_url = re.sub(r"\{[^}]*\}", "", raw_upload_url).strip()
        parsed = urllib.parse.urlsplit(base_url)
        expected_id = str(release_id) if _is_positive_int(release_id) else r"[1-9][0-9]*"
        path_re = rf"(?:/api/uploads)?/repos/{re.escape(repo.lower())}/releases/{expected_id}/assets"
        if (
            parsed.scheme != "https"
            or not parsed.hostname
            or parsed.username is not None
            or parsed.password is not None
            or parsed.query
            or parsed.fragment
            or "{" in base_url
            or "}" in base_url
            or not re.fullmatch(path_re, parsed.path.lower())
        ):
            raise ValueError(f"GitHub Release {tag} has invalid upload_url: {raw_upload_url!r}")
        return base_url
    if not _is_positive_int(release_id):
        raise RuntimeError(f"GitHub Release {tag} is missing upload_url and numeric id")
    return f"https://uploads.github.com/repos/{repo}/releases/{release_id}/assets"


def _upload_release_asset(upload_base_url: str, asset: Path, tag: str) -> None:
    parsed = urllib.parse.urlsplit(upload_base_url)
    query = [
        (key, value)
        for key, value in urllib.parse.parse_qsl(parsed.query, keep_blank_values=True)
        if key != "name"
    ]
    query.append(("name", asset.name))
    asset_url = urllib.parse.urlunsplit(
        (parsed.scheme, parsed.netloc, parsed.path, urllib.parse.urlencode(query), "")
    )
    upload_res = _run_gh(
        [
            "api",
            "--method",
            "POST",
            "-H",
            "Accept: application/vnd.github+json",
            "-H",
            "Content-Type: application/octet-stream",
            asset_url,
            "--input",
            str(asset),
        ]
    )
    if upload_res.returncode != 0:
        raise RuntimeError(
            f"Failed to upload release asset {asset.name!r} for {tag}: "
            f"{upload_res.stderr.strip() or upload_res.stdout.strip()}"
        )
    if upload_res.stdout.strip():
        uploaded = json.loads(upload_res.stdout)
        if not isinstance(uploaded, dict) or uploaded.get("state") != "uploaded" or uploaded.get("name") != asset.name:
            raise RuntimeError(
                f"Uploaded release asset {asset.name!r} for {tag} did not complete: {uploaded!r}"
            )


def inspect_release_assets(
    repo: str, release: dict, expected: dict[str, tuple[int, str]]
) -> tuple[list[str], list[dict]]:
    matched: set[str] = set()
    bad_assets: list[dict] = []
    for asset in release.get("assets") or []:
        name = asset.get("name")
        if not isinstance(name, str) or name not in expected or name in matched:
            bad_assets.append(asset)
            continue
        expected_size, expected_sha = expected[name]
        size = asset.get("size")
        if asset.get("state") != "uploaded" or type(size) is not int or size != expected_size:
            bad_assets.append(asset)
            continue
        if _asset_sha256(repo, asset) != expected_sha:
            bad_assets.append(asset)
            continue
        matched.add(name)
    missing = [name for name in expected if name not in matched]
    return missing, bad_assets


def release_is_complete(
    repo: str, tag: str, target_sha: str, expected: dict[str, tuple[int, str]]
) -> bool:
    if not resolve_remote_tag(repo, tag, target_sha):
        return False
    release = find_remote_release(repo, tag)
    if release is None or bool(release.get("draft")):
        return False
    missing, bad = inspect_release_assets(repo, release, expected)
    return not missing and not bad


def _verify_published_release(
    repo: str, tag: str, target_sha: str, expected: dict[str, tuple[int, str]]
) -> None:
    if not resolve_remote_tag(repo, tag, target_sha):
        raise RuntimeError(f"Verified tag {tag} at {target_sha} missing after release publication")
    release = find_remote_release(repo, tag)
    if release is None:
        raise RuntimeError(f"GitHub Release {tag} missing after publication")
    if bool(release.get("draft")):
        raise RuntimeError(f"GitHub Release {tag} is still a draft after publication")
    missing, bad = inspect_release_assets(repo, release, expected)
    if missing or bad:
        bad_names = [str(item.get("name")) for item in bad]
        raise RuntimeError(
            f"GitHub Release {tag} asset verification failed (missing={missing}, bad={bad_names})"
        )


def publish(payload_dir: Path, repo: str, target_sha: str, *, dry_run: bool = False) -> int:
    if not REPO_RE.fullmatch(repo):
        raise ValueError(f"Repository must be owner/name: {repo!r}")

    version, assets, release_info, artifact_info = verify_payload(payload_dir, target_sha)
    expected = expected_asset_identities(assets)
    assets_by_name = {asset.name: asset for asset in assets}
    tag = f"v{version}"
    notes = build_release_notes(version, target_sha, release_info, artifact_info)

    if dry_run:
        print(f"[dry-run] repo={repo} tag={tag} sha={target_sha}")
        for asset in assets:
            print(f"[dry-run] asset={asset}")
        print(notes)
        return 0

    tag_exists = resolve_remote_tag(repo, tag, target_sha)
    existing = find_remote_release(repo, tag)
    if existing is not None:
        is_draft = bool(existing.get("draft"))
        if not is_draft and not tag_exists:
            raise ValueError(
                f"GitHub Release {tag} already exists without a verified tag at {target_sha}"
            )
        if is_draft:
            commitish = existing.get("target_commitish")
            if not tag_exists and commitish != target_sha:
                raise ValueError(
                    f"Draft GitHub Release {tag} targets {commitish!r}, expected {target_sha!r}"
                )
            if (
                tag_exists
                and isinstance(commitish, str)
                and SHA40_RE.fullmatch(commitish)
                and commitish != target_sha
            ):
                raise ValueError(
                    f"Draft GitHub Release {tag} targets {commitish!r}, expected {target_sha!r}"
                )
        missing, bad = inspect_release_assets(repo, existing, expected)
        if not is_draft and not missing and not bad:
            print(f"GitHub Release {tag} already exists and is verified for {target_sha}; skipping.")
            return 0
        release_id = existing.get("id")
        if is_draft and not _is_positive_int(release_id):
            raise RuntimeError(f"Draft GitHub Release {tag} is missing numeric id")
        upload_base_url = _release_upload_base_url(repo, existing, tag) if missing else ""
        bad_asset_ids: list[tuple[int, dict]] = []
        for bad_asset in bad:
            asset_id = bad_asset.get("id")
            if not _is_positive_int(asset_id):
                raise RuntimeError(f"Cannot remove invalid asset without id: {bad_asset!r}")
            bad_asset_ids.append((asset_id, bad_asset))
        for asset_id, bad_asset in bad_asset_ids:
            del_res = _run_gh(["api", "--method", "DELETE", f"repos/{repo}/releases/assets/{asset_id}"])
            if del_res.returncode != 0:
                raise RuntimeError(
                    f"Failed to delete invalid asset {bad_asset.get('name')!r}: "
                    f"{del_res.stderr.strip() or del_res.stdout.strip()}"
                )
        for name in missing:
            _upload_release_asset(upload_base_url, assets_by_name[name], tag)
        if is_draft:
            existing_body = existing.get("body")
            final_body = (
                existing_body
                if isinstance(existing_body, str) and notes in existing_body
                else notes
            )
            patch_cmd = [
                "api",
                "--method",
                "PATCH",
                f"repos/{repo}/releases/{release_id}",
                "-F",
                "draft=false",
                "-f",
                f"tag_name={tag}",
                "-f",
                f"target_commitish={target_sha}",
                "-f",
                f"name={tag}",
                "-f",
                f"body={final_body}",
            ]
            patch_res = _run_gh(patch_cmd)
            if patch_res.returncode != 0:
                raise RuntimeError(
                    f"Failed to publish draft GitHub Release {tag}: "
                    f"{patch_res.stderr.strip() or patch_res.stdout.strip()}"
                )
        _verify_published_release(repo, tag, target_sha, expected)
        print(f"Resumed and verified GitHub Release {tag} for {target_sha}.")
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
    _verify_published_release(repo, tag, target_sha, expected)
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
