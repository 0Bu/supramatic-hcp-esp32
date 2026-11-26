#!/usr/bin/env python3
"""Evaluate inert PR metadata only; never load code from the PR checkout."""

import argparse
import json
import re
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
    title = live["title"]
    body = live.get("body") or ""
    if not isinstance(title, str) or not title.strip() or len(title) > 256:
        raise ValueError("missing or oversized PR title")
    if not isinstance(body, str) or len(body) > 65536:
        raise ValueError("oversized PR body")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--event", required=True, type=Path)
    parser.add_argument("--live", required=True, type=Path)
    args = parser.parse_args()
    try:
        # Bound both files before parsing; the event comes from Actions, the PR from its API.
        if any(path.stat().st_size > 1024 * 1024 for path in (args.event, args.live)):
            raise ValueError("PR metadata exceeds 1 MiB")
        check(json.loads(args.event.read_text()), json.loads(args.live.read_text()))
    except (OSError, ValueError, KeyError, TypeError) as exc:
        parser.exit(1, f"PR metadata gate: {exc}\n")
    print("Current PR identity, destination, metadata and head/base binding verified")


if __name__ == "__main__":
    main()
