#!/usr/bin/env python3
"""Validate a release payload or archived Pages tree without exposing file names."""
import argparse
import os
from pathlib import Path, PurePosixPath
import re
import runpy
import stat
import subprocess


INSTALLER = runpy.run_path(str(Path(__file__).with_name("serve-installer.py")))
INSTALLER_FILES = {
    "LICENSE", "manifest.json", "artifacts.json", INSTALLER["APP"],
    *INSTALLER["PARTS"].values(), *INSTALLER["STATIC_ASSETS"],
}
RELEASE_FILES = {"ota.zip", "source.tar.gz", "release.json"}
RELEASE_FILES.update(f"installer/{name}" for name in INSTALLER_FILES)
RELEASE_DIRS = {
    str(parent) for name in RELEASE_FILES for parent in PurePosixPath(name).parents
    if parent != PurePosixPath(".")
}
SITE_FILES = {".nojekyll", "index.html", "latest.json"}
VERSION = re.compile(r"(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)-dev", re.ASCII)


def validate_payload(folder):
    if folder.is_symlink() or not folder.is_dir():
        raise ValueError("Missing OTA release directory")
    files = set()
    for root, directories, names in os.walk(folder):
        for name in directories + names:
            path = Path(root) / name
            relative = path.relative_to(folder).as_posix()
            mode = path.lstat().st_mode
            if stat.S_ISDIR(mode) and relative in RELEASE_DIRS:
                continue
            if not stat.S_ISREG(mode) or mode & 0o111 or relative not in RELEASE_FILES:
                raise ValueError("Unexpected path or file mode in OTA release payload")
            files.add(relative)
    if files != RELEASE_FILES:
        raise ValueError("Incomplete OTA release payload")


def validate_tree(repository, tree):
    entries = subprocess.check_output(
        ["git", "-C", str(repository), "ls-tree", "-r", "--full-tree", "-z", tree],
        stderr=subprocess.DEVNULL,
    )
    site_files = set()
    releases = {}
    for entry in entries.rstrip(b"\0").split(b"\0"):
        if not entry:
            continue
        metadata, name = entry.split(b"\t", 1)
        mode, kind, _ = metadata.split()
        if (mode, kind) != (b"100644", b"blob"):
            raise ValueError("Unexpected file mode in OTA Pages archive")
        if not name.isascii():
            raise ValueError("Unexpected path in OTA Pages archive")
        path = name.decode("ascii")
        if path in SITE_FILES:
            site_files.add(path)
            continue
        parts = path.split("/", 2)
        if (len(parts) != 3 or parts[0] != "versions" or not VERSION.fullmatch(parts[1])
                or parts[2] not in RELEASE_FILES):
            raise ValueError("Unexpected path in OTA Pages archive")
        releases.setdefault(parts[1], set()).add(parts[2])
    if site_files != SITE_FILES or not releases or any(files != RELEASE_FILES for files in releases.values()):
        raise ValueError("Incomplete OTA Pages archive")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("tree", nargs="?", help="validate a Git tree instead of a release payload")
    args = parser.parse_args()
    try:
        if args.tree is None:
            validate_payload(args.directory)
        else:
            validate_tree(args.directory, args.tree)
    except ValueError as error:
        parser.exit(1, f"{error}\n")
    except (OSError, subprocess.CalledProcessError):
        parser.exit(1, "Could not read OTA publication layout\n")


if __name__ == "__main__":
    main()
