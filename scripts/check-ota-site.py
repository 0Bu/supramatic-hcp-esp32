#!/usr/bin/env python3
"""Validate exact release files and their byte identities before publishing Pages."""
import argparse
import gzip
import hashlib
import io
import json
import os
from pathlib import Path, PurePosixPath
import re
import runpy
import stat
import subprocess
import tempfile
import zipfile


SCRIPTS = Path(__file__).resolve().parent
INSTALLER = runpy.run_path(str(SCRIPTS / "serve-installer.py"))
DEPLOYER = runpy.run_path(str(SCRIPTS / "deploy-ota.py"))
VERSIONS = DEPLOYER["VERSIONS"]
BOOTSTRAP_VERSION = VERSIONS["BOOTSTRAP_VERSION"]
public_version = VERSIONS["public_version"]
parse_version = VERSIONS["parse_version"]
app_filename = VERSIONS["app_filename"]
ESPTOOL_JS_VERSION = INSTALLER["ESPTOOL_JS_VERSION"]
LEGACY_ESPTOOL_VERSIONS = {"0.7.0"}
ESPTOOL_IMPORT = re.compile(rb'from "\./vendor/esptool-js-([0-9]+\.[0-9]+\.[0-9]+)\.bundle\.js"')


def installer_esptool_assets(version):
    return {f"installer/{name}" for name in INSTALLER["esptool_assets"](version)}


RETIRED_ESPTOOL_FILES = {asset for version in LEGACY_ESPTOOL_VERSIONS
                         for asset in installer_esptool_assets(version)}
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
SITE_FILES = {".nojekyll", "index.html", "latest.json", "stable.json"}
HASH = re.compile(r"[0-9a-f]{64}\Z")
GIT_COMMIT = re.compile(r"[0-9a-f]{40}\Z")


def ota_files(version):
    return {"ota-artifact.json", "ota-artifact.sig", app_filename(version)}


def release_files(version, esptool_version=ESPTOOL_JS_VERSION):
    files = RELEASE_FILES if version == BOOTSTRAP_VERSION else RELEASE_FILES | ota_files(version)
    if esptool_version == ESPTOOL_JS_VERSION:
        return files
    return (files - installer_esptool_assets(ESPTOOL_JS_VERSION)) | installer_esptool_assets(esptool_version)


def installer_esptool_version(html):
    imports = ESPTOOL_IMPORT.findall(html)
    if len(imports) != 1:
        raise ValueError("Expected one versioned esptool-js bundle import")
    version = imports[0].decode("ascii")
    if version != ESPTOOL_JS_VERSION and version not in LEGACY_ESPTOOL_VERSIONS:
        raise ValueError("Unrecognized esptool-js version in the installer")
    return version


def render_installer_index(html, version):
    public_version(version)
    head = b"<head>\n"
    controller = b"  const controller = attachWebInstaller({\n"
    if html.count(head) != 1 or html.count(controller) != 1:
        raise ValueError("Unexpected public installer page structure")
    # Keep the archived installer and its assets together, including the exact source link.
    base = f'<base href="versions/{version}/installer/">\n'.encode("ascii")
    # Older archived installers resolve manifestPath against location.href, so pass an absolute URL.
    manifest = b'    manifestPath: new URL("manifest.json", document.baseURI).href,\n'
    return html.replace(head, head + base).replace(controller, controller + manifest)


def release_info(data, *, legacy=False):
    info = json.loads(data)
    if not isinstance(info, dict) or set(info) != {
        "version", "git_commit", "ota_zip_sha256", "source_tar_gz_sha256",
    }:
        raise ValueError("Invalid release metadata")
    if not legacy or info["version"] != BOOTSTRAP_VERSION:
        public_version(info["version"])
    for field, expression in (("git_commit", GIT_COMMIT), ("ota_zip_sha256", HASH),
                              ("source_tar_gz_sha256", HASH)):
        if not isinstance(info[field], str) or not expression.fullmatch(info[field]):
            raise ValueError("Invalid release metadata")
    return info


def read_ota_zip(data, version):
    sizes = {
        "ota-artifact.json": (1, 65536),
        "ota-artifact.sig": (384, 384),
        app_filename(version): (8192, 0x380000),
    }
    with zipfile.ZipFile(io.BytesIO(data)) as archive:
        entries = archive.infolist()
        if len(entries) != len(sizes) or set(archive.namelist()) != set(sizes):
            raise ValueError("Unexpected files in the signed OTA ZIP")
        for entry in entries:
            low, high = sizes[entry.filename]
            mode = stat.S_IFMT(entry.external_attr >> 16)
            if not low <= entry.file_size <= high or mode not in (0, stat.S_IFREG):
                raise ValueError("Invalid file size or mode in the signed OTA ZIP")
        return {entry.filename: archive.read(entry) for entry in entries}


def validate_source_checkout(source, info, checkout):
    command = ["git", "--no-replace-objects", "-C", str(checkout)]
    commit = info["git_commit"]
    if subprocess.run([*command, "merge-base", "--is-ancestor", commit, "HEAD"]).returncode:
        raise ValueError("Published source is not an ancestor of the checked-out main revision")
    if subprocess.check_output([*command, "show", f"{commit}:version.txt"]).decode().strip() != info["version"]:
        raise ValueError("Published version differs from the checked-out source history")
    prefix = f"supramatic-hcp-esp32-{info['version']}/"
    expected = subprocess.check_output([*command, "archive", "--format=tar", f"--prefix={prefix}", commit])
    with gzip.GzipFile(fileobj=io.BytesIO(source)) as archive:
        if archive.read(len(expected) + 1) != expected:
            raise ValueError("Published source bytes differ from the checked-out source history")


def validate_release(read_file, version, *, legacy=False, source_checkout=None):
    info = release_info(read_file("release.json"), legacy=legacy)
    if info["version"] != version:
        raise ValueError("Release metadata differs from the archive path")
    ota_zip = read_file("ota.zip")
    source = read_file("source.tar.gz")
    if hashlib.sha256(ota_zip).hexdigest() != info["ota_zip_sha256"]:
        raise ValueError("OTA ZIP digest differs from release metadata")
    if hashlib.sha256(source).hexdigest() != info["source_tar_gz_sha256"]:
        raise ValueError("Source archive digest differs from release metadata")
    with gzip.GzipFile(fileobj=io.BytesIO(source)) as archive:
        header = archive.read(1024)
    revision = subprocess.check_output(
        ["git", "get-tar-commit-id"], input=header, stderr=subprocess.DEVNULL
    ).strip().decode("ascii")
    if revision != info["git_commit"]:
        raise ValueError("Source archive does not match the release revision")
    if source_checkout is not None:
        validate_source_checkout(source, info, source_checkout)

    package = read_ota_zip(ota_zip, version)
    if version != BOOTSTRAP_VERSION:
        if any(read_file(name) != payload for name, payload in package.items()):
            raise ValueError("Stable OTA feed differs from the signed OTA ZIP")
    with tempfile.TemporaryDirectory(prefix="ota-site-verify-") as folder:
        directory = Path(folder)
        for name, data in package.items():
            (directory / name).write_bytes(data)
        bundle = DEPLOYER["Bundle"].load(directory)
    if (bundle.manifest["version"] != version or
            bundle.manifest["channel"] != parse_version(version)[1]):
        raise ValueError("Signed version or channel differs from release metadata")
    if read_file(f"installer/{INSTALLER['APP']}") != bundle.payload:
        raise ValueError("Installer app differs from the signed OTA payload")
    return info


def validate_payload(folder):
    if folder.is_symlink() or not folder.is_dir():
        raise ValueError("Missing OTA release directory")
    metadata = folder / "release.json"
    if metadata.is_symlink() or not metadata.is_file():
        raise ValueError("Incomplete OTA release payload")
    version = release_info(metadata.read_bytes())["version"]
    expected = release_files(version)
    files = set()
    for root, directories, names in os.walk(folder):
        for name in directories + names:
            path = Path(root) / name
            relative = path.relative_to(folder).as_posix()
            mode = path.lstat().st_mode
            if stat.S_ISDIR(mode) and relative in RELEASE_DIRS:
                continue
            if not stat.S_ISREG(mode) or mode & 0o111 or relative not in expected:
                raise ValueError("Unexpected path or file mode in OTA release payload")
            files.add(relative)
    if files != expected:
        raise ValueError("Incomplete OTA release payload")
    if installer_esptool_version((folder / "installer/index.html").read_bytes()) != ESPTOOL_JS_VERSION:
        raise ValueError("New installer payload must import the current esptool-js bundle")
    validate_release(lambda name: (folder / name).read_bytes(), version)


def validate_tree(repository, tree, *, before_prune=False, source_checkout=None):
    def git(*args):
        return subprocess.check_output(
            ["git", "-C", str(repository), *args], stderr=subprocess.DEVNULL
        )

    entries = git("ls-tree", "-r", "--full-tree", "-z", tree)
    site_files = {}
    releases = {}
    for entry in entries.rstrip(b"\0").split(b"\0"):
        if not entry:
            continue
        metadata, name = entry.split(b"\t", 1)
        mode, kind, oid = metadata.split()
        if (mode, kind) != (b"100644", b"blob"):
            raise ValueError("Unexpected file mode in OTA Pages archive")
        if not name.isascii():
            raise ValueError("Unexpected path in OTA Pages archive")
        path = name.decode("ascii")
        if path in SITE_FILES:
            site_files[path] = oid
            continue
        parts = path.split("/", 2)
        if len(parts) != 3 or parts[0] != "versions":
            raise ValueError("Unexpected path in OTA Pages archive")
        _, version, filename = parts
        if not before_prune or version != BOOTSTRAP_VERSION:
            public_version(version)
        if filename not in release_files(version) and filename not in RETIRED_ESPTOOL_FILES:
            raise ValueError("Unexpected path in OTA Pages archive")
        releases.setdefault(version, {})[filename] = oid
    if not releases or site_files.keys() != SITE_FILES:
        raise ValueError("Incomplete OTA Pages archive")
    if not before_prune and len(releases) != 1:
        raise ValueError("The public OTA site must contain exactly one stable release")
    for version, files in releases.items():
        if "installer/index.html" not in files:
            raise ValueError("Incomplete OTA Pages archive")
        installer_release = installer_esptool_version(git("cat-file", "blob", files["installer/index.html"]))
        if files.keys() != release_files(version, installer_release):
            raise ValueError("Incomplete or unexpected OTA Pages archive assets")

    latest = max(releases, key=lambda version: parse_version(version)[0])
    public_version(latest)
    if site_files["latest.json"] != releases[latest]["release.json"]:
        raise ValueError("Latest release metadata differs from the newest archived release")
    pointer = (json.dumps({"version": latest}, separators=(",", ":")) + "\n").encode("ascii")
    if git("cat-file", "blob", site_files["stable.json"]) != pointer:
        raise ValueError("Stable offer differs from the newest archived stable release")
    if not before_prune:
        installer = git("cat-file", "blob", releases[latest]["installer/index.html"])
        if git("cat-file", "blob", site_files["index.html"]) != render_installer_index(installer, latest):
            raise ValueError("Pages root differs from the current Web Installer")

    for version, files in releases.items():
        info = validate_release(
            lambda name: git("cat-file", "blob", files[name]), version, legacy=before_prune,
            source_checkout=source_checkout if version == latest else None,
        )
        if version == latest:
            current = info
    return current


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("tree", nargs="?", help="validate a Git tree instead of a release payload")
    parser.add_argument("--before-prune", action="store_true", help="read the archived input before pruning")
    parser.add_argument("--source-checkout", type=Path, help="compare the surviving release with trusted main history")
    parser.add_argument("--write-installer-index", action="store_true", help="render the Pages root from the archived installer")
    args = parser.parse_args()
    if args.tree is None and (args.before_prune or args.source_checkout is not None):
        parser.error("archive migration and source checks require a Git tree")
    if args.write_installer_index and args.tree is not None:
        parser.error("rendering the installer requires a Pages directory")
    try:
        if args.write_installer_index:
            version = release_info((args.directory / "latest.json").read_bytes())["version"]
            html = (args.directory / "versions" / version / "installer/index.html").read_bytes()
            (args.directory / "index.html").write_bytes(render_installer_index(html, version))
        elif args.tree is None:
            validate_payload(args.directory)
        else:
            validate_tree(args.directory, args.tree, before_prune=args.before_prune,
                          source_checkout=args.source_checkout)
    except (ValueError, DEPLOYER["DeploymentError"]) as error:
        parser.exit(1, f"{error}\n")
    except (KeyError, TypeError, OSError, subprocess.SubprocessError, zipfile.BadZipFile):
        parser.exit(1, "Could not read or verify OTA publication files\n")


if __name__ == "__main__":
    main()
