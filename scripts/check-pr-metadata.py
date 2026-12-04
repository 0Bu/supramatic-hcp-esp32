#!/usr/bin/env python3
"""Evaluate inert PR metadata only; never load code from the PR checkout."""

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

HOOKS_DIR = Path(__file__).resolve().parents[1] / "tools" / "agent-hooks"
if str(HOOKS_DIR) not in sys.path:
    sys.path.insert(0, str(HOOKS_DIR))

from pr_gate_lib import validate_pr_body  # noqa: E402


def extract_filenames(files_payload: object) -> list[str]:
    if not isinstance(files_payload, list):
        raise ValueError("PR files metadata must be a JSON list")
    entries: list[object] = []
    for item in files_payload:
        if isinstance(item, list):
            entries.extend(item)
        else:
            entries.append(item)
    names: list[str] = []
    for entry in entries:
        if not isinstance(entry, dict) or not isinstance(entry.get("filename"), str):
            raise ValueError("invalid PR file metadata entry")
        names.append(entry["filename"])
    return names


def is_fork_pr(live: dict, repository: str) -> bool:
    head = live.get("head") or {}
    if "repo" not in head:
        return False
    head_repo = head["repo"]
    return head_repo is None or head_repo.get("full_name") != repository


def check(event: dict, live: dict, files_payload: object | None = None) -> None:
    event_pr = event["pull_request"]
    repository = event["repository"]["full_name"]
    if event_pr["number"] != live["number"] or live["state"] != "open":
        raise ValueError("PR identity/state changed")
    if live["base"]["repo"]["full_name"] != repository or live["base"]["ref"] != "main":
        raise ValueError("unexpected PR destination")
    for side in ("head", "base"):
        sha = live[side]["sha"]
        if not isinstance(sha, str) or not re.fullmatch(r"[0-9a-f]{40}", sha):
            raise ValueError(f"invalid {side} SHA")
        if sha != event_pr[side]["sha"]:
            raise ValueError(f"stale {side} SHA: rerun the PR workflow")
        if live[side].get("ref") != event_pr[side].get("ref"):
            raise ValueError(f"stale {side} branch: rerun the PR workflow")
    title = live["title"]
    body = live.get("body") or ""
    if not isinstance(title, str) or not title.strip() or len(title) > 256:
        raise ValueError("missing or oversized PR title")
    if not isinstance(body, str) or len(body) > 65536:
        raise ValueError("oversized PR body")
    if (
        files_payload is not None
        and not live["head"].get("ref", "").startswith("renovate/maintenance-")
        and not is_fork_pr(live, repository)
    ):
        changed_files = extract_filenames(files_payload)
        errors = validate_pr_body(body, live["head"]["sha"], changed_files)
        if errors:
            raise ValueError("; ".join(errors))


MAINTENANCE_TARGETS = {
    b".github/workflows/renovate.yml": (
        b"100644",
        frozenset({b"renovatebot/github-action"}),
    ),
    b".github/workflows/build.yml": (
        b"100644",
        frozenset({b"actions/setup-node", b"node"}),
    ),
    b"scripts/test-home-browser.sh": (
        b"100755",
        frozenset({b"playwright", b"mcr.microsoft.com/playwright"}),
    ),
}


def _normalize_maintenance_file(path: bytes, content: bytes) -> bytes:
    """Redact only allowlisted non-firmware pin changes for diff comparison."""
    if path == b".github/workflows/renovate.yml":
        pin = re.compile(
            rb"(?m)^([ \t]*-?[ \t]*uses:[ \t]*renovatebot/github-action@)[0-9a-f]{40}"
            rb"([ \t]+#[ \t]+)v[0-9]+\.[0-9]+\.[0-9]+[ \t]*$"
        )
        normalized, count = pin.subn(rb"\1<revision>\2v<major>.<minor>.<patch>", content)
        if count != 1:
            raise ValueError("Renovate maintenance requires one commit-pinned action")
        return normalized

    if path == b".github/workflows/build.yml":
        pin = re.compile(
            rb"(?m)^([ \t]*-?[ \t]*uses:[ \t]*actions/setup-node@)[0-9a-f]{40}"
            rb"([ \t]+#[ \t]+)v[0-9]+\.[0-9]+\.[0-9]+[ \t]*$"
        )
        node_pin = re.compile(
            rb"(?m)^([ \t]*node-version:[ \t]*)(?:'[0-9]+(?:\.[0-9]+){0,2}'"
            rb"|\"[0-9]+(?:\.[0-9]+){0,2}\"|[0-9]+(?:\.[0-9]+){0,2})[ \t]*$"
        )
        _, marker, host = content.partition(b"\n  mechanical_gates:\n")
        host, next_job, _ = host.partition(b"\n  compile_esp32s3:\n")
        if not (marker and next_job and pin.search(host) and node_pin.search(host)):
            raise ValueError("Renovate Node setup and runtime must remain in the host-test job")
        normalized, pin_count = pin.subn(rb"\1<revision>\2v<major>.<minor>.<patch>", content)
        normalized, node_count = node_pin.subn(rb"\1<version>", normalized)
        if pin_count != 1 or node_count != 1:
            raise ValueError("Renovate maintenance requires one Node setup action and version pin")
        return normalized

    if path == b"scripts/test-home-browser.sh":
        version_check = re.compile(rb"(\.version !== \")([0-9]+\.[0-9]+\.[0-9]+)(\")")
        npm_hint = re.compile(rb"(\bplaywright@)([0-9]+\.[0-9]+\.[0-9]+)\b")
        docker_image = re.compile(
            rb"(?m)^(image='mcr\.microsoft\.com/playwright:v)([0-9]+\.[0-9]+\.[0-9]+)"
            rb"(-noble@sha256:)[0-9a-f]{64}('[ \t]*)$"
        )
        versions = set()
        for pattern in (version_check, npm_hint, docker_image):
            matches = list(pattern.finditer(content))
            if len(matches) != 1:
                raise ValueError("Renovate Playwright maintenance requires exact runtime pins")
            versions.add(matches[0].group(2))
        if len(versions) != 1:
            raise ValueError("Renovate Playwright maintenance must keep Docker and npm versions aligned")
        normalized, c1 = version_check.subn(rb"\1<version>\3", content)
        normalized, c2 = npm_hint.subn(rb"\1<version>", normalized)
        normalized, c3 = docker_image.subn(rb"\1<version>\3<digest>\4", normalized)
        if (c1, c2, c3) != (1, 1, 1):
            raise ValueError("Renovate Playwright maintenance requires exact runtime pins")
        return normalized

    raise ValueError("Unsupported Renovate maintenance path")


def check_renovate_maintenance(live: dict) -> None:
    """Accept only allowlisted non-firmware pin changes on an automerge branch."""
    if not live["head"].get("ref", "").startswith("renovate/maintenance-"):
        return
    base_repo = (live.get("base", {}).get("repo") or {}).get("full_name")
    if base_repo and is_fork_pr(live, base_repo):
        raise ValueError("Renovate maintenance branches must originate from this repository")
    base, head = (live[side]["sha"] for side in ("base", "head"))

    def git(*args: str) -> bytes:
        return subprocess.check_output(["git", *args], stderr=subprocess.DEVNULL)

    changes = git("diff", "--raw", "-z", "--no-ext-diff", "--no-renames", base, head, "--").split(b"\0")
    if len(changes) != 3 or changes[1] not in MAINTENANCE_TARGETS:
        raise ValueError("Renovate maintenance must change exactly one allowlisted file")
    metadata, path, _ = changes
    expected_mode, _ = MAINTENANCE_TARGETS[path]
    fields = metadata.split()
    if fields[:2] != [b":" + expected_mode, expected_mode] or fields[-1:] != [b"M"]:
        raise ValueError("Renovate maintenance must preserve the file mode")

    normalized = [
        _normalize_maintenance_file(path, git("show", f"{revision}:{path.decode('ascii')}"))
        for revision in (base, head)
    ]
    if normalized[0] != normalized[1]:
        raise ValueError("Renovate maintenance changed more than the allowed dependency pins")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--event", required=True, type=Path)
    parser.add_argument("--live", required=True, type=Path)
    parser.add_argument("--files", type=Path, default=None)
    args = parser.parse_args()
    try:
        # Bound metadata files before parsing; inputs come from Actions and GitHub's API.
        paths = [args.event, args.live] + ([args.files] if args.files is not None else [])
        if any(path.stat().st_size > 1024 * 1024 for path in paths):
            raise ValueError("PR metadata exceeds 1 MiB")
        live = json.loads(args.live.read_text())
        files_payload = json.loads(args.files.read_text()) if args.files is not None else None
        check(json.loads(args.event.read_text()), live, files_payload)
        check_renovate_maintenance(live)
    except (OSError, ValueError, KeyError, TypeError, subprocess.CalledProcessError) as exc:
        parser.exit(1, f"PR metadata gate: {exc}\n")
    print("Current PR identity, destination, metadata, SHA-bound stamps and head/base binding verified")


if __name__ == "__main__":
    main()
