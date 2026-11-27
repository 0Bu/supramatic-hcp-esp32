#!/usr/bin/env python3
"""Evaluate inert PR metadata only; never load code from the PR checkout."""

import argparse
import json
import re
import subprocess
from pathlib import Path


def check(event: dict, live: dict) -> None:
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


MAINTENANCE_ACTIONS = {
    b".github/workflows/renovate.yml": b"renovatebot/github-action",
    b".github/workflows/build.yml": b"actions/setup-node",
}


def check_renovate_maintenance(live: dict) -> None:
    """Accept only a same-major action pin change on an automerge branch."""
    if not live["head"].get("ref", "").startswith("renovate/maintenance-"):
        return
    base, head = (live[side]["sha"] for side in ("base", "head"))

    def git(*args: str) -> bytes:
        return subprocess.check_output(["git", *args], stderr=subprocess.DEVNULL)

    changes = git("diff", "--raw", "-z", "--no-ext-diff", "--no-renames", base, head, "--").split(b"\0")
    if len(changes) != 3 or changes[1] not in MAINTENANCE_ACTIONS:
        raise ValueError("Renovate maintenance must change exactly one allowlisted workflow")
    metadata, path, _ = changes
    fields = metadata.split()
    if fields[:2] != [b":100644", b"100644"] or fields[-1:] != [b"M"]:
        raise ValueError("Renovate maintenance must preserve the workflow file mode")

    action = MAINTENANCE_ACTIONS[path]
    pin = re.compile(
        rb"(?m)^([ \t]*-?[ \t]*uses:[ \t]*" + re.escape(action)
        + rb"@)[0-9a-f]{40}([ \t]+#[ \t]+v[0-9]+)\.[0-9]+\.[0-9]+[ \t]*$"
    )
    normalized = []
    for revision in (base, head):
        workflow = git("show", f"{revision}:{path.decode('ascii')}")
        if action == b"actions/setup-node":
            _, marker, host = workflow.partition(b"\n  mechanical_gates:\n")
            host, next_job, _ = host.partition(b"\n  compile_esp32s3:\n")
            if not (marker and next_job and pin.search(host)):
                raise ValueError("Renovate Node setup must remain in the host-test job")
        content, count = pin.subn(rb"\1<revision>\2.<minor>.<patch>", workflow)
        if count != 1:
            raise ValueError("Renovate maintenance requires one commit-pinned action")
        normalized.append(content)
    if normalized[0] != normalized[1]:
        raise ValueError("Renovate maintenance changed more than the same-major action pin")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--event", required=True, type=Path)
    parser.add_argument("--live", required=True, type=Path)
    args = parser.parse_args()
    try:
        # Bound both files before parsing; the event comes from Actions, the PR from its API.
        if any(path.stat().st_size > 1024 * 1024 for path in (args.event, args.live)):
            raise ValueError("PR metadata exceeds 1 MiB")
        live = json.loads(args.live.read_text())
        check(json.loads(args.event.read_text()), live)
        check_renovate_maintenance(live)
    except (OSError, ValueError, KeyError, TypeError, subprocess.CalledProcessError) as exc:
        parser.exit(1, f"PR metadata gate: {exc}\n")
    print("Current PR identity, destination, metadata and head/base binding verified")


if __name__ == "__main__":
    main()
