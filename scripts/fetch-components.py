#!/usr/bin/env python3
"""Fetch exact public archives; verify the entire patched vendor tree offline."""
import argparse
import hashlib
import json
import importlib.util
import os
import re
import shutil
import stat
import subprocess
import tarfile
import tempfile
import urllib.request
from pathlib import Path, PurePosixPath

ROOT = Path(__file__).resolve().parents[1]
CACHE = ROOT / ".cache" / "upstream"
VENDOR = ROOT / ".cache" / "vendor"


def local_seed_candidates(filename):
    """Return local cache paths (env override or main worktree) that may hold the archive."""
    candidates = []
    override = os.environ.get("SUPRAMATIC_UPSTREAM_CACHE")
    if override:
        candidates.append(Path(override) / filename)
    dot_git = ROOT / ".git"
    try:
        if dot_git.is_file():
            text = dot_git.read_text(encoding="utf-8").strip()
            if text.startswith("gitdir:"):
                gitdir = Path(text.split(":", 1)[1].strip())
                if not gitdir.is_absolute():
                    gitdir = (ROOT / gitdir).resolve()
                commondir_file = gitdir / "commondir"
                if commondir_file.is_file():
                    common = (gitdir / commondir_file.read_text(encoding="utf-8").strip()).resolve()
                    main_root = common.parent
                    if main_root != ROOT:
                        candidates.append(main_root / ".cache" / "upstream" / filename)
    except OSError:
        pass
    return candidates


def try_seed_from_local(component, temporary):
    """Copy a pinned archive from a local cache only when it is a regular file matching SHA-256."""
    filename = f'{component["name"]}.tar.gz'
    max_bytes = 100 * 1024 * 1024
    flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0)
    for candidate in local_seed_candidates(filename):
        try:
            if candidate.is_symlink():
                continue
            fd = os.open(candidate, flags)
            try:
                info = os.fstat(fd)
                if not stat.S_ISREG(info.st_mode) or info.st_size > max_bytes:
                    continue
                hasher = hashlib.sha256()
                with os.fdopen(fd, "rb") as source, temporary.open("wb") as output:
                    fd = -1
                    total = 0
                    while chunk := source.read(1024 * 1024):
                        total += len(chunk)
                        if total > max_bytes:
                            break
                        hasher.update(chunk)
                        output.write(chunk)
                    else:
                        if hasher.hexdigest() == component["sha256"]:
                            return True
            finally:
                if fd >= 0:
                    os.close(fd)
            temporary.unlink(missing_ok=True)
        except OSError:
            temporary.unlink(missing_ok=True)
            continue
    return False


def pins():
    data = json.loads((ROOT / "dependencies.lock.json").read_text())
    if data.get("schema") != 1:
        raise ValueError("unsupported lock schema")
    if {c["name"] for c in data["components"]} != {"esp-homekit-sdk"}:
        raise ValueError("unexpected component inventory")
    for component in data["components"]:
        if not re.fullmatch(r"[0-9a-f]{40}", component["commit"]):
            raise ValueError("invalid source commit")
        if not re.fullmatch(r"[0-9a-f]{64}", component["sha256"]):
            raise ValueError("invalid archive hash")
        expected = {
            "esp-homekit-sdk": "espressif/esp-homekit-sdk",
        }[component["name"]]
        if component["url"] != f'https://codeload.github.com/{expected}/tar.gz/{component["commit"]}':
            raise ValueError("unexpected source URL")
    matter = data.get("matter")
    if (not isinstance(matter, dict)
            or not isinstance(matter.get("esp_matter_commit"), str)
            or not isinstance(matter.get("chip_commit"), str)
            or not re.fullmatch(r"[0-9a-f]{40}", matter["esp_matter_commit"])
            or not re.fullmatch(r"[0-9a-f]{40}", matter["chip_commit"])):
        raise ValueError("invalid Matter/CHIP source commit")
    return data["components"]


def archive(component, offline):
    path = CACHE / f'{component["name"]}.tar.gz'
    if not path.exists():
        if offline:
            raise ValueError(f"missing archive: {path}; fetch first")
        CACHE.mkdir(parents=True, exist_ok=True)
        temporary = path.with_suffix(".download")
        try:
            if not try_seed_from_local(component, temporary):
                with urllib.request.urlopen(component["url"], timeout=45) as source, temporary.open("wb") as output:
                    total = 0
                    while block := source.read(1024 * 1024):
                        total += len(block)
                        if total > 100 * 1024 * 1024:
                            raise ValueError("archive too large")
                        output.write(block)
            temporary.replace(path)
        finally:
            temporary.unlink(missing_ok=True)
    if path.is_symlink() or hashlib.sha256(path.read_bytes()).hexdigest() != component["sha256"]:
        raise ValueError(f"archive hash mismatch: {component['name']}")
    return path


def extract(source, destination):
    """No traversal, links, special files or duplicate archive members."""
    with tarfile.open(source, "r:gz") as bundle:
        seen = set()
        total = 0
        prefix = None
        for member in bundle:
            path = PurePosixPath(member.name)
            if path.is_absolute() or ".." in path.parts or not path.parts:
                raise ValueError("unsafe archive path")
            if prefix is None:
                prefix = path.parts[0]
            if path.parts[0] != prefix:
                raise ValueError("multiple archive roots")
            relative = Path(*path.parts[1:])
            if relative == Path("."):
                if not member.isdir():
                    raise ValueError("invalid archive root")
                continue
            if relative in seen:
                raise ValueError("duplicate archive path")
            seen.add(relative)
            target = destination / relative
            if member.isdir():
                target.mkdir(parents=True, exist_ok=True)
            elif member.isfile():
                total += member.size
                if total > 256 * 1024 * 1024:
                    raise ValueError("expanded archive too large")
                target.parent.mkdir(parents=True, exist_ok=True)
                with bundle.extractfile(member) as incoming, target.open("wb") as output:
                    shutil.copyfileobj(incoming, output)
            else:
                raise ValueError("links/special members are not allowed")


def prepare(component, path, offline=False):
    extract(archive(component, offline=offline), path)
    for patch in sorted((ROOT / "patches" / component["name"]).glob("*.patch")):
        subprocess.run(["patch", "--batch", "--forward", "-p1", "-i", str(patch)],
                       cwd=path, check=True, stdout=subprocess.DEVNULL)
    spec = importlib.util.spec_from_file_location("hap_overlays", ROOT / "integrations/esp_hap/overlays.py")
    overlay = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(overlay)
    manifest = json.loads((ROOT / "dependencies.lock.json").read_text())
    pin = {
        "commit": component["commit"],
        "idf": (ROOT / "esp-idf-toolchain.txt").read_text().strip().split("@", 1)[0].lstrip("v"),
    }
    for name in ("json_generator", "json_parser", "libsodium", "mdns"):
        pin[name] = manifest["managed"]["espressif/" + name]
    overlay.apply(path, pin)


def inventory(path):
    if path.is_symlink():
        raise ValueError("vendor directory cannot be a symlink")
    result = {}
    for item in path.rglob("*"):
        if item.is_symlink() or not (item.is_dir() or item.is_file()):
            raise ValueError("vendor links/special files forbidden")
        if item.is_file():
            result[item.relative_to(path).as_posix()] = hashlib.sha256(item.read_bytes()).hexdigest()
    return result


def main(args):
    components = pins()
    if args.verify_pins:
        print("Vendor URL/commit/hash pins valid")
        return
    if not args.check:
        VENDOR.mkdir(parents=True, exist_ok=True)
    for component in components:
        # Download before preparation so offline --check never uses the network.
        archive(component, offline=args.check)
        target = VENDOR / component["name"]
        stage_parent = None if args.check else VENDOR
        with tempfile.TemporaryDirectory(prefix="vendor-check-", dir=stage_parent) as temp:
            expected = Path(temp)
            prepare(component, expected, offline=args.check)
            if target.exists():
                if inventory(target) != inventory(expected):
                    raise ValueError(f"modified vendor tree: {component['name']}; preserve and inspect it")
            elif args.check:
                raise ValueError(f"missing vendor tree: {component['name']}")
            else:
                shutil.copytree(expected, target)
        print(f'{component["name"]} {component["version"]}: exact archive + project changes verified')


if __name__ == "__main__":
    PARSER = argparse.ArgumentParser(description=__doc__)
    PARSER.add_argument("--check", action="store_true", help="offline: verify every vendor file")
    PARSER.add_argument("--verify-pins", action="store_true", help="validate lock syntax/URLs offline")
    ARGS = PARSER.parse_args()
    try:
        main(ARGS)
    except (ValueError, OSError, subprocess.CalledProcessError, tarfile.TarError) as error:
        PARSER.exit(1, f"fetch-components: {error}\n")
