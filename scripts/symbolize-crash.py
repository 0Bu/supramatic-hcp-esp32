#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
"""Resolve addresses from a saved diagnostics report using the exact crash ELF."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys


def symbolize(report, elf: Path, addr2line: str) -> None:
    if not isinstance(report, dict) or type(report.get("schema")) is not int or report["schema"] != 1:
        raise ValueError("unsupported diagnostics schema")
    crash = report.get("crash")
    if not isinstance(crash, dict) or crash.get("status") != "valid":
        raise ValueError("no valid stored crash summary")
    digest = crash.get("elf_sha256")
    if not isinstance(digest, str) or re.fullmatch(r"[0-9a-f]{64}", digest) is None or digest == "0" * 64:
        raise ValueError("stored crash summary lacks a complete ELF SHA-256")

    pc, frames = crash.get("pc"), crash.get("backtrace")
    if not isinstance(frames, list) or len(frames) > 16 or any(
        type(address) is not int or not 0 <= address <= 0xFFFFFFFF for address in (pc, *frames)
    ):
        raise ValueError("invalid addresses in stored crash summary")
    addresses = [pc, *frames] if not frames or frames[0] != pc else frames
    addresses = [f"0x{address:08x}" for address in addresses if address]
    if not addresses:
        raise ValueError("stored crash summary contains no addresses to resolve")

    sha = hashlib.sha256()
    with elf.open("rb") as file:
        for block in iter(lambda: file.read(1 << 20), b""):
            sha.update(block)
    if sha.hexdigest() != digest:
        raise ValueError("ELF SHA-256 does not match the stored crash")
    if crash.get("backtrace_corrupt") is True:
        print("The stored backtrace is marked corrupt. Resolved frames may be incomplete.", file=sys.stderr)
    subprocess.run([addr2line, "-a", "-f", "-C", "-i", "-e", str(elf), *addresses], check=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path, help="saved MCP get_diagnostics JSON")
    parser.add_argument("elf", type=Path, help="ELF whose SHA-256 matches the stored crash")
    parser.add_argument("--addr2line", default="xtensa-esp32s3-elf-addr2line", help="path to the ESP32-S3 SDK tool")
    args = parser.parse_args()
    try:
        symbolize(json.loads(args.report.read_text(encoding="utf-8")), args.elf, args.addr2line)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{parser.prog}: {error}\n")


if __name__ == "__main__":
    main()
