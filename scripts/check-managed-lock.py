#!/usr/bin/env python3
"""Check exact generated Component Manager pins, hashes and target (no PyYAML needed)."""
import argparse
import hashlib
import json
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
EXPECTED_LOCKS = {"dependencies.lock.json", "dependencies.lock.homekit", "dependencies.lock.homekit_matter"}


def validate_inventory(directory):
    # bus_only has no registry dependencies and must not gain a generated lock.
    paths = list(directory.glob("dependencies.lock*"))
    if {path.name for path in paths} != EXPECTED_LOCKS:
        raise ValueError("unexpected or missing dependency lock file")
    if any(path.is_symlink() or not path.is_file() for path in paths):
        raise ValueError("dependency locks must be regular files, never symlinks")


def validate(text, manifest, matter=False):
    # Narrow parser for Component Manager's generated dependency-block shape.
    # Its full YAML/schema interpretation remains the IDF manager's responsibility.
    section = text.split("dependencies:\n", 1)[1].split("\ndirect_dependencies:", 1)[0]
    blocks = re.findall(r"(?m)^  ([^\s]+):\n((?:(?:    .*|)\n?)*)", section)
    selected = manifest["matter"] if matter else manifest
    if len(blocks) != len(selected["managed"]) + 1 or {name for name, _ in blocks} != {"idf", *selected["managed"]}:
        raise ValueError("unexpected or duplicate managed dependency")
    for name, block in blocks:
        versions = re.findall(r"(?m)^    version: (.+)$", block)
        expected = ((ROOT / "esp-idf-toolchain.txt").read_text().strip().split("@", 1)[0][1:]
                    if name == "idf" else selected["managed"][name])
        if versions != [expected]:
            raise ValueError(f"managed version drift: {name}")
        if name != "idf":
            hashes = re.findall(r"(?m)^    component_hash: ([0-9a-f]{64})$", block)
            if hashes != [selected["managed_hashes"][name]]:
                raise ValueError(f"managed hash drift: {name}")
    if re.findall(r"(?m)^target: (.+)$", text) != ["esp32s3"]:
        raise ValueError("managed lock target mismatch")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--profile", choices=("bus_only", "homekit", "homekit_matter"), default="homekit")
    parser.add_argument("--fingerprint", action="store_true")
    args = parser.parse_args()
    try:
        validate_inventory(ROOT)
        path = ROOT / "dependencies.lock.homekit"
        body = path.read_text()
        manifest = json.loads((ROOT / "dependencies.lock.json").read_text())
        validate(body, manifest)
        validate((ROOT / "dependencies.lock.homekit_matter").read_text(), manifest, matter=True)
        # Bind the complete allowed inventory, not just the HomeKit file. The
        # inventory check also enforces the absent bus_only lock before/after.
        fingerprint = hashlib.sha256(args.profile.encode())
        for name in sorted(EXPECTED_LOCKS):
            fingerprint.update(name.encode() + b"\0" + (ROOT / name).read_bytes())
        print(fingerprint.hexdigest() if args.fingerprint else
              f"Managed locks ({args.profile}): exact pins/hash/target/inventory valid")
    except (OSError, ValueError, KeyError, IndexError) as error:
        parser.exit(1, f"managed-lock: {error}\n")


if __name__ == "__main__":
    main()
