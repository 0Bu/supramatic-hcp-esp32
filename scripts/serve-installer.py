#!/usr/bin/env python3
"""Assemble the Web Serial installer from an ESP32-S3 build.

In the offer, manifest.json binds the application SHA-256, artifacts.json binds every part's size
and SHA-256 to that exact manifest, and scripts/check-web-installer-plan.py verifies the flash geometry against partitions.csv. Web Serial
requires HTTPS or localhost. The local server binds to 127.0.0.1. Static publication requires a
verified signed product bundle and creates the site without opening a listening socket.
"""
import argparse
import functools
import hashlib
import http.server
import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BOARDS = ("atoms3_lite_a131",)
APP = "supramatic-hcp-esp32.bin"
PARTS = {
    "bootloader/bootloader.bin": "supramatic-hcp-esp32-web-bootloader.bin",
    "partition_table/partition-table.bin": "supramatic-hcp-esp32-web-partition-table.bin",
    "ota_data_initial.bin": "supramatic-hcp-esp32-web-ota_data_initial.bin",
}
ESP_FLASHER_STUB_VERSION = "1.5.0"
ESP_FLASHER_STUB_ESP32S3_SHA256 = "7b414c1efb473c724e5b62e8fa0785370111c407a7b1f70b3afe747a47390403"
FLASH_ORDER = {0x0: 0, 0x8000: 1, 0x80000: 2, 0x20000: 3}


def stub_assets(version):
    prefix = f"vendor/esp-flasher-stub-{version}"
    return (
        f"{prefix}-esp32s3.json",
        f"{prefix}.LICENSE-APACHE",
        f"{prefix}.LICENSE-MIT",
    )


STATIC_ASSETS = (
    "index.html", "garage-icon.svg",
    "esp-serial-flasher.mjs", "web-installer.mjs", "serial-port-release.mjs", "matter-setup.mjs", "setup-card.mjs",
    *stub_assets(ESP_FLASHER_STUB_VERSION),
    "vendor/qrcode-generator-2.0.4.mjs", "vendor/qrcode-generator-MIT.txt",
)
PRESERVED_ARTIFACTS = ("manifest.json", "artifacts.json", APP, *PARTS.values())


def build_dir(board, profile="homekit"):
    if board not in BOARDS:
        raise ValueError("unsupported board")
    return ROOT / "build" / profile


def assemble(board, build, site, check_board=True, artifact_dir=None, profile="homekit", *, public=False):
    if profile not in ("homekit", "homekit_matter"):
        raise ValueError("unsupported firmware profile")
    if board not in BOARDS:
        raise ValueError("unsupported board")
    config_path = build / "sdkconfig"
    requires_signed = (
        config_path.is_file()
        and "CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT=y" in config_path.read_text().splitlines()
    )
    if public and (profile != "homekit_matter" or not requires_signed or artifact_dir is None):
        raise ValueError("static publication requires a verified signed homekit_matter build")
    sdk_wrapper = ROOT / ('scripts/matter-docker.sh' if profile == 'homekit_matter' else 'scripts/idf-docker.sh')
    if check_board:
        # The actual compiler arguments must name the selected hardware (scripts/check-target-build.py).
        subprocess.run([str(sdk_wrapper), 'python3', 'scripts/check-target-build.py',
                        profile, '--board', board, '--build-dir',
                        str(build.resolve().relative_to(ROOT))], check=True)
    description = json.loads((build / "project_description.json").read_text())
    flasher = json.loads((build / "flasher_args.json").read_text())
    if description["project_name"] != "supramatic-hcp-esp32" or description["target"] != "esp32s3":
        raise ValueError("not a supramatic-hcp-esp32 ESP32-S3 build")
    signed_data = None
    if requires_signed:
        if artifact_dir is None:
            raise ValueError('This build requires a verified signed OTA bundle; pass --artifact-dir')
        artifact_dir = artifact_dir.resolve()
        relative = artifact_dir.relative_to(ROOT)
        index = artifact_dir/'ota-artifact.json'
        raw_index = index.read_bytes()
        subprocess.run([str(sdk_wrapper), 'python3', 'scripts/verify-ota-artifact.py', str(relative)], check=True)
        if index.read_bytes() != raw_index:
            raise ValueError('Bundle index changed during verification')
        signed_info = json.loads(raw_index)
        if signed_info.get('profile', 'homekit') != profile:
            raise ValueError('Signed bundle firmware profile differs from build')
        if Path(signed_info['file']).name != signed_info['file']:
            raise ValueError('Invalid signed artifact path')
        signed_data = (artifact_dir/signed_info['file']).read_bytes()
        unsigned = (build/description['app_bin']).read_bytes()
        if (signed_info['version'] != description['project_version'] or
                signed_info['unsigned_bytes'] != len(unsigned) or
                not signed_data.startswith(unsigned)):
            raise ValueError('Signed bundle does not match this build')
        if signed_info['sha256'] != hashlib.sha256(signed_data).hexdigest():
            raise ValueError('Signed image changed after verification')
        if signed_info['partition_table_sha256'] != hashlib.sha256((build/'partition_table/partition-table.bin').read_bytes()).hexdigest():
            raise ValueError('Signed bundle partition table differs from build')
        if signed_info['bootloader_sha256'] != hashlib.sha256((build/'bootloader/bootloader.bin').read_bytes()).hexdigest():
            raise ValueError('Signed bundle bootstrap differs from build')
    files, parts = {}, []
    for offset, relative in flasher["flash_files"].items():
        if relative in PARTS:
            published = PARTS[relative]
        elif relative == description["app_bin"]:
            published = APP
        else:
            raise ValueError(f"unexpected flash file: {relative}")
        files[published] = signed_data if published == APP and signed_data is not None else (build / relative).read_bytes()
        parts.append({"path": published, "offset": int(offset, 16)})
    if sorted(files) != sorted([*PARTS.values(), APP]):
        raise ValueError("build does not contain exactly bootloader, partition table, OTA data and app")
    if requires_signed:
        initial = (artifact_dir/'ota-data-initial.bin').read_bytes()
        if hashlib.sha256(initial).hexdigest() != signed_info['initial_otadata_sha256']:
            raise ValueError('Initial boot baseline changed after verification')
        files[PARTS['ota_data_initial.bin']] = initial
    manifest = {
        "name": "supramatic-hcp-esp32", "version": description["project_version"], "board": board,
        "new_install_prompt_erase": True, "firmware_profile": profile,
        "provenance": {"app_sha256": hashlib.sha256(files[APP]).hexdigest()},
        "builds": [{"chipFamily": "ESP32-S3", "parts": sorted(parts, key=lambda part: FLASH_ORDER.get(part["offset"], 99))}],
    }
    raw_manifest = (json.dumps(manifest, separators=(",", ":")) + "\n").encode()
    index = {"schema_version": 1, "manifest_sha256": hashlib.sha256(raw_manifest).hexdigest(),
             "artifacts": [{"path": name, "size": len(data), "sha256": hashlib.sha256(data).hexdigest()}
                           for name, data in sorted(files.items())]}
    if public:
        copy_static_installer(site)
        stub_json = site / stub_assets(ESP_FLASHER_STUB_VERSION)[0]
        if hashlib.sha256(stub_json.read_bytes()).hexdigest() != ESP_FLASHER_STUB_ESP32S3_SHA256:
            raise ValueError("Installer stub does not match the pinned esp-flasher-stub distribution")
        shutil.copyfile(ROOT / "LICENSE", site / "LICENSE")
        for name, data in files.items():
            (site / name).write_bytes(data)
        (site / "manifest.json").write_bytes(raw_manifest)
        (site / "artifacts.json").write_text(json.dumps(index, indent=2) + "\n")
        subprocess.run([sys.executable, str(ROOT / "scripts/check-web-installer-plan.py"),
                        str(site / "manifest.json"), str(ROOT / "partitions.csv")], check=True)
        return manifest
    site.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".installer-stage-", dir=site.parent) as folder:
        staged = Path(folder) / "installer"
        shutil.copytree(ROOT / "installer", staged)
        stub_json = staged / stub_assets(ESP_FLASHER_STUB_VERSION)[0]
        if hashlib.sha256(stub_json.read_bytes()).hexdigest() != ESP_FLASHER_STUB_ESP32S3_SHA256:
            raise ValueError("Installer stub does not match the pinned esp-flasher-stub distribution")
        shutil.copyfile(ROOT / "LICENSE", staged / "LICENSE")
        for name, data in files.items():
            (staged / name).write_bytes(data)
        (staged / "manifest.json").write_bytes(raw_manifest)
        (staged / "artifacts.json").write_text(json.dumps(index, indent=2) + "\n")
        subprocess.run([sys.executable, str(ROOT / "scripts/check-web-installer-plan.py"),
                        str(staged / "manifest.json"), str(ROOT / "partitions.csv")], check=True)
        if site.exists() or site.is_symlink():
            shutil.rmtree(site)
        staged.replace(site)
    return manifest


def copy_static_installer(site, source_root=ROOT):
    source_root = Path(source_root).resolve()
    source = source_root / "installer"
    site.mkdir()
    for name in STATIC_ASSETS:
        asset = source / name
        if not asset.is_file() or asset.resolve() != asset:
            raise ValueError(f"missing or linked installer asset: {name}")
        target = site / name
        target.parent.mkdir(exist_ok=True)
        shutil.copyfile(asset, target)
    page = site / "index.html"
    markup = page.read_text(encoding="utf-8")
    local_mode = 'data-install-mode="local"'
    if markup.count(local_mode) != 1:
        raise ValueError("installer page has no unique installation mode")
    page.write_text(markup.replace(local_mode, 'data-install-mode="public"'), encoding="utf-8")


def verify_preserved_artifacts(site):
    for name in PRESERVED_ARTIFACTS:
        path = site / name
        if path.is_symlink() or not path.is_file():
            raise ValueError(f"missing or linked preserved installer artifact: {name}")
    raw_manifest = (site / "manifest.json").read_bytes()
    index = json.loads((site / "artifacts.json").read_text(encoding="utf-8"))
    if not isinstance(index, dict) or type(index.get("schema_version")) is not int or index["schema_version"] != 1:
        raise ValueError("unsupported preserved artifacts.json schema")
    if index.get("manifest_sha256") != hashlib.sha256(raw_manifest).hexdigest():
        raise ValueError("preserved manifest.json differs from artifacts.json")
    expected_binaries = sorted([*PARTS.values(), APP])
    entries = index.get("artifacts")
    if (
        not isinstance(entries, list)
        or not all(isinstance(entry, dict) and isinstance(entry.get("path"), str) for entry in entries)
        or sorted(entry["path"] for entry in entries) != expected_binaries
    ):
        raise ValueError("preserved artifacts.json does not list the expected firmware binaries")
    for entry in entries:
        data = (site / entry["path"]).read_bytes()
        if type(entry.get("size")) is not int or len(data) != entry["size"] or hashlib.sha256(data).hexdigest() != entry.get("sha256"):
            raise ValueError(f"preserved firmware artifact mismatch: {entry['path']}")


def refresh_static_installer(site, source_root=ROOT):
    site = Path(site)
    if site.is_symlink() or not site.is_dir():
        raise ValueError(f"missing or linked installer directory: {site}")
    source_root = Path(source_root).resolve()
    if not source_root.is_dir():
        raise ValueError(f"missing installer source root: {source_root}")
    license_file = source_root / "LICENSE"
    if not license_file.is_file() or license_file.resolve() != license_file:
        raise ValueError("missing or linked LICENSE")
    verify_preserved_artifacts(site)
    with tempfile.TemporaryDirectory(prefix=".installer-refresh-", dir=site.parent) as folder:
        staged = Path(folder) / "installer"
        copy_static_installer(staged, source_root=source_root)
        stub_json = staged / stub_assets(ESP_FLASHER_STUB_VERSION)[0]
        if hashlib.sha256(stub_json.read_bytes()).hexdigest() != ESP_FLASHER_STUB_ESP32S3_SHA256:
            raise ValueError("Installer stub does not match the pinned esp-flasher-stub distribution")
        shutil.copyfile(license_file, staged / "LICENSE")
        for name in PRESERVED_ARTIFACTS:
            shutil.copyfile(site / name, staged / name)
        for path in staged.rglob("*"):
            if path.is_file():
                path.chmod(0o644)
        verify_preserved_artifacts(staged)
        backup = Path(folder) / "previous"
        site.rename(backup)
        try:
            staged.replace(site)
        except OSError:
            backup.rename(site)
            raise


def assemble_public(board, build, site, artifact_dir, profile):
    if site.exists() or site.is_symlink():
        raise FileExistsError(f"installer output already exists: {site}")
    with tempfile.TemporaryDirectory(prefix=".installer-", dir=site.parent) as folder:
        staged = Path(folder) / "installer"
        manifest = assemble(board, build, staged, artifact_dir=artifact_dir, profile=profile, public=True)
        site.mkdir()
        try:
            staged.replace(site)
        except OSError:
            site.rmdir()
            raise
        return manifest


class Handler(http.server.SimpleHTTPRequestHandler):
    extensions_map = {**http.server.SimpleHTTPRequestHandler.extensions_map,
                      ".mjs": "text/javascript", ".js": "text/javascript", ".svg": "image/svg+xml",
                      ".json": "application/json", ".bin": "application/octet-stream",
                      ".license-apache": "text/plain; charset=utf-8",
                      ".license-mit": "text/plain; charset=utf-8"}

    def end_headers(self):
        self.send_header("Cache-Control", "no-store")
        super().end_headers()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--board", choices=BOARDS, default=BOARDS[0])
    parser.add_argument("--profile", choices=("homekit", "homekit_matter"), default="homekit_matter")
    parser.add_argument("--port", type=int, default=8765)
    parser.add_argument("--artifact-dir", type=Path, help="verified signed OTA bundle for this exact build")
    parser.add_argument("--build-dir", type=Path, help="explicit SDK build directory, including a ULP bridge")
    parser.add_argument("--no-serve", action="store_true", help="assemble only")
    parser.add_argument("--output-dir", type=Path, help="new directory for a signed static installer, without serving")
    parser.add_argument(
        "--refresh-static-dir",
        type=Path,
        help="refresh static installer assets in an existing public installer directory while preserving signed firmware artifacts",
    )
    parser.add_argument(
        "--source-root",
        type=Path,
        help="repository checkout root for static installer assets (with --refresh-static-dir)",
    )
    args = parser.parse_args()
    if args.refresh_static_dir is not None:
        if any(value is not None for value in (args.output_dir, args.artifact_dir, args.build_dir)):
            parser.error("--refresh-static-dir cannot be combined with build or output flags")
        try:
            refresh_static_installer(args.refresh_static_dir.absolute(), source_root=args.source_root or ROOT)
        except (KeyError, OSError, ValueError, json.JSONDecodeError) as error:
            parser.exit(1, f"Installer refresh failed: {error}\n")
        print(f"refreshed static installer assets in {args.refresh_static_dir.absolute()}")
        return
    if args.source_root is not None:
        parser.error("--source-root requires --refresh-static-dir")
    build = args.build_dir or build_dir(args.board, args.profile)
    if args.output_dir is not None:
        site = args.output_dir.absolute()
        try:
            manifest = assemble_public(args.board, build, site, args.artifact_dir, args.profile)
        except (KeyError, OSError, ValueError, subprocess.CalledProcessError) as error:
            parser.exit(1, f"Installer assembly failed: {error}\n")
        print(f"static installer {manifest['version']} for {args.board} in {site}")
        return
    site = ROOT / "build" / "installer" / args.board
    try:
        manifest = assemble(args.board, build, site, artifact_dir=args.artifact_dir, profile=args.profile)
    except (KeyError, OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Installer assembly failed: {error}\n")
    print(f"installer: {manifest['version']} for {args.board} in {site.relative_to(ROOT)}")
    if args.no_serve:
        return
    handler = functools.partial(Handler, directory=str(site))
    server = http.server.ThreadingHTTPServer(("127.0.0.1", args.port), handler)
    print(f"open http://localhost:{args.port}/ in Chrome or Edge (Ctrl+C stops)")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
