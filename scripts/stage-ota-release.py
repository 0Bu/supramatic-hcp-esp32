#!/usr/bin/env python3
"""Stage the public OTA download and corresponding source from a verified build."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]
OTA_INDEX_FILES = ("ota-artifact.json", "ota-artifact.sig")

spec = importlib.util.spec_from_file_location("deploy_ota", ROOT / "scripts/deploy-ota.py")
deploy_ota = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = deploy_ota
spec.loader.exec_module(deploy_ota)
public_version = deploy_ota.VERSIONS["public_version"]


def checked_head():
    head = subprocess.check_output(
        ["git", "rev-parse", "--verify", "HEAD^{commit}"], cwd=ROOT, text=True
    ).strip()
    expected = os.environ.get("GITHUB_SHA")
    if expected is not None and expected != head:
        raise ValueError("the checkout does not match GITHUB_SHA")

    for index_args in (["--cached", "HEAD"], []):
        result = subprocess.run(
            ["git", "diff", "--quiet", "--no-ext-diff", *index_args, "--"], cwd=ROOT
        )
        if result.returncode:
            raise ValueError("the index and tracked working tree must match HEAD")
    return head


def sha256(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def stage(bundle_dir, output):
    head = checked_head()
    subprocess.run(
        [sys.executable, str(ROOT / "scripts/check-publication.py"), "--index"],
        cwd=ROOT,
        check=True,
    )
    bundle = deploy_ota.Bundle.load(bundle_dir)
    version = (ROOT / "version.txt").read_text().strip()
    _, channel = public_version(version)
    if bundle.manifest["version"] != version:
        raise ValueError("signed artifact version differs from version.txt")

    with tempfile.TemporaryDirectory(prefix=".ota-release-", dir=output.parent) as tmp:
        snapshot = Path(tmp) / "ota"
        snapshot.mkdir()
        for name in OTA_INDEX_FILES:
            (snapshot / name).write_bytes((bundle_dir / name).read_bytes())
        app_name = bundle.manifest["file"]
        (snapshot / app_name).write_bytes(bundle.payload)

        # Verify the exact bytes to be packed, including the copied index and signature.
        if deploy_ota.Bundle.load(snapshot) != bundle:
            raise ValueError("the signed OTA input changed during staging")

        staged = Path(tmp) / "release"
        staged.mkdir(mode=0o755)
        ota_zip = staged / "ota.zip"
        with zipfile.ZipFile(ota_zip, "x", compression=zipfile.ZIP_DEFLATED) as archive:
            for name in (*OTA_INDEX_FILES, app_name):
                archive.write(snapshot / name, arcname=name)
        if channel == "stable":
            for name in (*OTA_INDEX_FILES, app_name):
                (snapshot / name).replace(staged / name)

        source_archive = staged / "source.tar.gz"
        subprocess.run(
            [
                "git", "archive", "--format=tar.gz",
                f"--prefix=supramatic-hcp-esp32-{version}/",
                f"--output={source_archive}", head,
            ],
            cwd=ROOT,
            check=True,
        )

        info = {
            "version": version,
            "git_commit": head,
            "ota_zip_sha256": sha256(ota_zip),
            "source_tar_gz_sha256": sha256(source_archive),
        }
        (staged / "release.json").write_text(json.dumps(info, indent=2) + "\n")

        if checked_head() != head:
            raise ValueError("the checkout changed during release staging")
        output.mkdir()
        try:
            staged.replace(output)
        except OSError:
            output.rmdir()
            raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bundle", type=Path, help="full signed bundle after SDK verification")
    parser.add_argument("output", type=Path, help="new release directory in an existing parent")
    args = parser.parse_args()
    try:
        stage(args.bundle.resolve(), args.output.absolute())
    except (deploy_ota.DeploymentError, KeyError, OSError, ValueError, subprocess.CalledProcessError) as exc:
        parser.exit(1, f"OTA release staging failed: {exc}\n")


if __name__ == "__main__":
    main()
