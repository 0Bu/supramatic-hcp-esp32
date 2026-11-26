#!/usr/bin/env python3
"""Generate the signed main image's expected immutable ULP and shared-ABI identity."""
import argparse
import hashlib
import json
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
INPUTS = ["spikes/ulp-hcp/owner-contract.json"] + [
    "spikes/ulp-hcp/main/shared/" + p for p in ("probe.h", "restart_proof.h", "owner_state.h")]


def identity():
    contract = json.loads((ROOT / INPUTS[0]).read_text())
    digest = hashlib.sha256()
    for name in INPUTS:
        digest.update(name.encode() + b"\0" + (ROOT / name).read_bytes() + b"\0")
    return contract, digest.digest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--header", type=Path, required=True)
    args = parser.parse_args()
    contract, digest = identity()
    data = digest + bytes.fromhex(contract["ulp_sha256"])
    content = "// Generated expected identity; checked against actual ELF before signing.\n#pragma once\n"
    content += "#define POC_OWNER_IDENTITY_BYTES {" + ",".join(str(v) for v in data) + "}\n"
    for key in ("ulp_bytes", "shared_offset", "shared_bytes", "mutable_start"):
        content += "#define POC_EXPECTED_" + key.upper() + " " + str(contract[key]) + "U\n"
    args.header.parent.mkdir(parents=True, exist_ok=True)
    if not args.header.exists() or args.header.read_text() != content:
        args.header.write_text(content)


if __name__ == "__main__":
    main()
