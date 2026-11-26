#!/usr/bin/env python3
"""Assemble the local web installer from a homekit build and serve it on http://localhost.

In the offer, manifest.json binds the application SHA-256, artifacts.json binds every part's size
and SHA-256 to that exact manifest, and scripts/check-web-installer-plan.py verifies the flash geometry against partitions.csv. Web Serial
requires a secure context, which includes localhost; the server binds to 127.0.0.1 only. This script
never touches USB or flashes hardware; the browser does that after the user selects a port.
"""
import argparse
import functools
import hashlib
import http.server
import json
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BOARDS = ("atoms3_lite_a131",)
APP = "supramatic-hcp-esp32.bin"
PARTS = {
    "bootloader/bootloader.bin": "supramatic-hcp-esp32-web-bootloader.bin",
    "partition_table/partition-table.bin": "supramatic-hcp-esp32-web-partition-table.bin",
    "ota_data_initial.bin": "supramatic-hcp-esp32-web-ota_data_initial.bin",
}


def build_dir(board, profile="homekit"):
    if board not in BOARDS:
        raise ValueError("unsupported board")
    return ROOT / "build" / profile


def assemble(board, build, site, check_board=True, artifact_dir=None, profile="homekit"):
    if profile not in ("homekit", "homekit_matter"):
        raise ValueError("unsupported firmware profile")
    if board not in BOARDS:
        raise ValueError("unsupported board")
    if check_board:
        # The actual compiler arguments must name the selected hardware (scripts/check-target-build.py).
        subprocess.run([str(ROOT/'scripts/idf-docker.sh'), 'python3', 'scripts/check-target-build.py',
                        profile, '--board', board, '--build-dir',
                        str(build.resolve().relative_to(ROOT))], check=True)
    description = json.loads((build / "project_description.json").read_text())
    flasher = json.loads((build / "flasher_args.json").read_text())
    if description["project_name"] != "supramatic-hcp-esp32" or description["target"] != "esp32s3":
        raise ValueError("not a supramatic-hcp-esp32 ESP32-S3 build")
    signed_data = None
    config_path = build / 'sdkconfig'
    requires_signed = config_path.is_file() and 'CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT=y\n' in config_path.read_text()
    if requires_signed:
        if artifact_dir is None:
            raise ValueError('This build requires a verified signed OTA bundle; pass --artifact-dir')
        artifact_dir = artifact_dir.resolve()
        relative = artifact_dir.relative_to(ROOT)
        index = artifact_dir/'ota-artifact.json'
        raw_index = index.read_bytes()
        subprocess.run([str(ROOT/'scripts/idf-docker.sh'), 'python3', 'scripts/verify-ota-artifact.py', str(relative)], check=True)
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
        "builds": [{"chipFamily": "ESP32-S3", "parts": sorted(parts, key=lambda part: part["offset"])}],
    }
    raw_manifest = (json.dumps(manifest, separators=(",", ":")) + "\n").encode()
    index = {"schema_version": 1, "manifest_sha256": hashlib.sha256(raw_manifest).hexdigest(),
             "artifacts": [{"path": name, "size": len(data), "sha256": hashlib.sha256(data).hexdigest()}
                           for name, data in sorted(files.items())]}
    shutil.rmtree(site, ignore_errors=True)
    shutil.copytree(ROOT / "installer", site)
    for name, data in files.items():
        (site / name).write_bytes(data)
    (site / "manifest.json").write_bytes(raw_manifest)
    (site / "artifacts.json").write_text(json.dumps(index, indent=2) + "\n")
    subprocess.run([sys.executable, str(ROOT / "scripts/check-web-installer-plan.py"),
                    str(site / "manifest.json"), str(ROOT / "partitions.csv")], check=True)
    return manifest


class Handler(http.server.SimpleHTTPRequestHandler):
    extensions_map = {**http.server.SimpleHTTPRequestHandler.extensions_map,
                      ".mjs": "text/javascript", ".js": "text/javascript", ".svg": "image/svg+xml",
                      ".json": "application/json", ".bin": "application/octet-stream"}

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
    args = parser.parse_args()
    site = ROOT / "build" / "installer" / args.board
    build = args.build_dir or build_dir(args.board, args.profile)
    manifest = assemble(args.board, build, site, artifact_dir=args.artifact_dir, profile=args.profile)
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
