#!/usr/bin/env python3
"""Require real diagnostics from isolated intentionally broken probes."""

import argparse
import subprocess
import sys
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("probe", type=Path)
    args = parser.parse_args()
    controls = [("asan", ("AddressSanitizer", "heap-use-after-free")),
                ("ubsan", ("runtime error: signed integer overflow",))]
    if sys.platform.startswith("linux"):
        controls.append(("lsan", ("LeakSanitizer", "detected memory leaks")))
    for mode, markers in controls:
        try:
            result = subprocess.run([str(args.probe), mode], check=False, capture_output=True, text=True, timeout=5)
        except (OSError, subprocess.TimeoutExpired) as exc:
            parser.exit(1, f"{mode} negative control could not execute: {exc}\n")
        if result.returncode == 0 or any(marker not in result.stderr for marker in markers):
            parser.exit(1, f"{mode} negative control failed to produce its expected sanitizer diagnostic\n")
        print(f"{mode} negative control detected")


if __name__ == "__main__":
    main()
