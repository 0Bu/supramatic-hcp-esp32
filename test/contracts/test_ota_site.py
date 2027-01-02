import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import unittest
from unittest.mock import patch
from urllib.parse import urljoin
import zipfile


ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("check_ota_site", ROOT / "scripts/check-ota-site.py")
checker = importlib.util.module_from_spec(spec)
spec.loader.exec_module(checker)
BOOTSTRAP = checker.BOOTSTRAP_VERSION
STABLE = "0.7.59"


def create_files(root, names):
    for name in names:
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("fixture")


def installer_html(legacy_esptool_version=None, *, stub_version=checker.ESP_FLASHER_STUB_VERSION):
    if legacy_esptool_version is not None:
        return f'''<head>
<title>Install supramatic-hcp-esp32</title>
</head>
<script type="module">
  import {{ ESPLoader, Transport }} from "./vendor/esptool-js-{legacy_esptool_version}.bundle.js";
  const controller = attachWebInstaller({{
    root,
  }});
</script>'''
    stub = stub_version
    return f'''<head>
<title>Install supramatic-hcp-esp32</title>
</head>
<p><a href="./vendor/esp-flasher-stub-{stub}.LICENSE-APACHE">esp-flasher-stub (Apache-2.0)</a> · <a href="./vendor/esp-flasher-stub-{stub}.LICENSE-MIT">MIT</a></p>
<script type="module">
  import {{ attachWebInstaller }} from "./web-installer.mjs";
  const controller = attachWebInstaller({{
    root,
  }});
</script>'''


def flasher_source(stub_version=checker.ESP_FLASHER_STUB_VERSION):
    return f'import("./vendor/esp-flasher-stub-{stub_version}-esp32s3.json", {{ with: {{ type: "json" }} }});\n'


def sha(data):
    return hashlib.sha256(data).hexdigest()


def git(repository, *command):
    environment = {name: value for name, value in os.environ.items() if not name.startswith("GIT_")}
    environment.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull)
    return subprocess.check_output(["git", "-C", str(repository), *command], env=environment)


class OtaSiteTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        folder = tempfile.TemporaryDirectory()
        cls.addClassCleanup(folder.cleanup)
        cls.fixture = Path(folder.name)
        cls.key = cls.fixture / "fixture.pem"
        security = cls.fixture / "security"
        security.mkdir()
        subprocess.run(
            ["openssl", "genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:3072",
             "-out", str(cls.key)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True
        )
        subprocess.run(
            ["openssl", "pkey", "-in", str(cls.key), "-pubout", "-out", str(security / "ota-public-key.txt")],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True
        )
        fixtures = checker.DEPLOYER["Bundle"].load.__func__.__globals__
        cls.enterClassContext(patch.dict(fixtures, ROOT=cls.fixture))

        repo = cls.fixture / "source"
        cls.source_repo = repo
        repo.mkdir()
        git(repo, "init", "--quiet", "--template=")
        (repo / "LICENSE").write_text("Source fixture")
        (repo / "version.txt").write_text(STABLE)
        git(repo, "add", "LICENSE", "version.txt")
        git(repo, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
            "-c", "commit.gpgsign=false", "commit", "--quiet", "-m", "Source fixture")
        cls.commit = git(repo, "rev-parse", "HEAD").decode().strip()

    def signed_package(self, version):
        data = bytearray(8192)
        data[0] = 0xe9
        struct.pack_into("<H", data, 12, 9)
        struct.pack_into("<I", data, 32, 0xabcd5432)
        data[0x30:0x30 + len(version)] = version.encode("ascii")
        name = b"supramatic-hcp-esp32"
        data[0x50:0x50 + len(name)] = name
        _, channel = checker.parse_version(version)
        data[288:352] = struct.pack(
            "<16s24s8sII8s", b"SMHCP-OTA-v1", b"atoms3_lite_a131", channel.encode("ascii"),
            1, 1, bytes(8)
        )
        data[352:384] = struct.pack("<16s4I", b"SMHCP-CAPS-v1", 2, 2, 1, 0)
        data[384:512] = struct.pack("<8s6I", b"HCPULP1", 1, 8160, 6000, 6200, 552, 104) + bytes([1]) * 96
        manifest = checker.DEPLOYER["image_info"](data)
        manifest.update(file=checker.app_filename(version), bytes=len(data), sha256=sha(data))
        index = json.dumps(manifest).encode()
        signature = subprocess.check_output(
            ["openssl", "dgst", "-sha256", "-sign", str(self.key), "-sigopt", "rsa_padding_mode:pss",
             "-sigopt", "rsa_pss_saltlen:32", "-sigopt", "rsa_mgf1_md:sha256"], input=index
        )
        return {"ota-artifact.json": index, "ota-artifact.sig": signature, manifest["file"]: bytes(data)}

    def release(
        self,
        directory,
        version,
        legacy_esptool_version=None,
        *,
        legacy=False,
        legacy_stub_version=None,
        legacy_stub_bytes=None,
    ):
        files = checker.release_files(version, legacy_esptool_version, legacy_stub_version)
        if legacy:
            files = files | checker.LEGACY_RELEASE_FILES
        create_files(directory, files)
        stub_version = legacy_stub_version or checker.ESP_FLASHER_STUB_VERSION
        (directory / "installer/index.html").write_text(
            installer_html(legacy_esptool_version, stub_version=stub_version)
        )
        if legacy_esptool_version is None:
            (directory / "installer/esp-serial-flasher.mjs").write_text(flasher_source(stub_version))
            stub_asset = checker.INSTALLER["stub_assets"](stub_version)[0]
            if legacy_stub_version is not None:
                (directory / "installer" / stub_asset).write_bytes(legacy_stub_bytes)
            else:
                shutil.copyfile(ROOT / "installer" / stub_asset, directory / "installer" / stub_asset)
        package = self.signed_package(version)
        with zipfile.ZipFile(directory / "ota.zip", "w") as archive:
            for name, data in package.items():
                archive.writestr(name, data)
                if version != BOOTSTRAP:
                    (directory / name).write_bytes(data)
        (directory / "installer" / checker.INSTALLER["APP"]).write_bytes(package[checker.app_filename(version)])
        info = {
            "version": version, "git_commit": self.commit,
            "ota_zip_sha256": sha((directory / "ota.zip").read_bytes()),
        }
        if legacy:
            (directory / "source.tar.gz").write_bytes(b"legacy-source")
            info["source_tar_gz_sha256"] = sha((directory / "source.tar.gz").read_bytes())
        (directory / "release.json").write_text(json.dumps(info))
        return package

    def test_payload_requires_stable_version_and_exact_inventory(self):
        with tempfile.TemporaryDirectory() as temporary:
            bootstrap = Path(temporary) / "bootstrap"
            self.release(bootstrap, BOOTSTRAP)
            with self.assertRaisesRegex(ValueError, "requires a stable firmware version"):
                checker.validate_payload(bootstrap)
            root = Path(temporary) / "stable"
            self.release(root, STABLE)
            checker.validate_payload(root)
            extra = root / "unexpected.bin"
            extra.write_text("unexpected")
            with self.assertRaisesRegex(ValueError, "Unexpected path"):
                checker.validate_payload(root)
            extra.unlink()
            target = root / "installer" / "index.html"
            target.unlink()
            with self.assertRaisesRegex(ValueError, "Incomplete"):
                checker.validate_payload(root)
            target.symlink_to(root / "release.json")
            with self.assertRaisesRegex(ValueError, "Unexpected path"):
                checker.validate_payload(root)

    def test_stable_public_files_match_signed_zip_and_installer(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            package = self.release(root, STABLE)
            checker.validate_payload(root)
            (root / "source.tar.gz").write_bytes(b"unexpected")
            with self.assertRaisesRegex(ValueError, "Unexpected path"):
                checker.validate_payload(root)
            (root / "source.tar.gz").unlink()
            index = root / "installer/index.html"
            for legacy_version in ("0.7.0", "0.7.1", "0.8.1"):
                index.write_text(installer_html(legacy_version))
                with self.assertRaisesRegex(ValueError, "must not import esptool-js"):
                    checker.validate_payload(root)
            index.write_text(installer_html())
            flasher_js = root / "installer/esp-serial-flasher.mjs"
            flasher_js.write_text(flasher_source("9.9.9"))
            with self.assertRaisesRegex(ValueError, "pinned esp-flasher-stub binary"):
                checker.validate_payload(root)
            flasher_js.write_text(flasher_source())
            stub_asset = root / "installer" / checker.INSTALLER["stub_assets"](checker.ESP_FLASHER_STUB_VERSION)[0]
            original_stub = stub_asset.read_bytes()
            stub_asset.write_bytes(b"altered")
            with self.assertRaisesRegex(ValueError, "pinned SHA-256"):
                checker.validate_payload(root)
            stub_asset.write_bytes(original_stub)
            app = root / checker.app_filename(STABLE)
            app.write_bytes(b"altered")
            with self.assertRaisesRegex(ValueError, "Stable OTA feed differs"):
                checker.validate_payload(root)
            app.write_bytes(package[app.name])
            installer = root / "installer" / checker.INSTALLER["APP"]
            installer.write_bytes(b"altered")
            with self.assertRaisesRegex(ValueError, "Installer app differs"):
                checker.validate_payload(root)
            installer.write_bytes(package[app.name])
            metadata = root / "release.json"
            info = json.loads(metadata.read_text())
            metadata.write_text(json.dumps({**info, "source_tar_gz_sha256": "0" * 64}))
            with self.assertRaisesRegex(ValueError, "Invalid release metadata"):
                checker.validate_payload(root)
            metadata.write_text(json.dumps(info))
            package["ota-artifact.sig"] = bytes(384)
            with zipfile.ZipFile(root / "ota.zip", "w") as archive:
                for name, data in package.items():
                    archive.writestr(name, data)
                    (root / name).write_bytes(data)
            metadata.write_text(json.dumps({**info, "ota_zip_sha256": sha((root / "ota.zip").read_bytes())}))
            with self.assertRaisesRegex(checker.DEPLOYER["DeploymentError"], "signature verification failed"):
                checker.validate_payload(root)

    def test_archive_accepts_legacy_layout_only_before_pruning(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)

            def validate(*, before_prune=False):
                git(root, "add", "--all")
                return checker.validate_tree(root, git(root, "write-tree").decode().strip(), before_prune=before_prune)

            git(root, "init", "--quiet", "--template=")
            git(root, "config", "core.filemode", "true")
            create_files(root, checker.SITE_FILES)
            bootstrap = root / "versions" / BOOTSTRAP
            self.release(bootstrap, BOOTSTRAP, "0.7.0", legacy=True)
            latest = root / "latest.json"
            latest.write_bytes((bootstrap / "release.json").read_bytes())
            pointer = root / "stable.json"
            pointer.write_text(f'{{"version":"{STABLE}"}}\n')
            with self.assertRaisesRegex(ValueError, "requires a stable firmware version"):
                validate(before_prune=True)
            stable = root / "versions" / STABLE
            self.release(stable, STABLE)
            latest.write_bytes((stable / "release.json").read_bytes())
            with self.assertRaisesRegex(ValueError, "requires a stable firmware version"):
                validate()
            self.assertEqual(validate(before_prune=True)["version"], STABLE)
            legacy_index = bootstrap / "installer/index.html"
            legacy_index.write_text(installer_html())
            with self.assertRaisesRegex(ValueError, "Incomplete or unexpected OTA Pages archive assets"):
                validate(before_prune=True)
            legacy_index.write_text(installer_html("0.7.0"))
            stray_bundle = next(asset for asset in checker.installer_esptool_assets("0.8.1")
                                if asset.endswith(".bundle.js"))
            create_files(stable, [stray_bundle])
            with self.assertRaisesRegex(ValueError, "Incomplete or unexpected OTA Pages archive assets"):
                validate(before_prune=True)
            (stable / stray_bundle).unlink()
            pointer.write_text(f'{{"version":"{STABLE}","url":"https://example.invalid"}}\n')
            with self.assertRaisesRegex(ValueError, "Stable offer differs"):
                validate(before_prune=True)
            pointer.write_text(f'{{"version":"{STABLE}"}}\n')

            unapproved = root / "versions" / "0.7.60-dev" / "release.json"
            create_files(unapproved.parent, [unapproved.name])
            with self.assertRaisesRegex(ValueError, "requires a stable firmware version"):
                validate(before_prune=True)
            unapproved.unlink()

            ota_zip = bootstrap / "ota.zip"
            ota_zip.chmod(0o755)
            with self.assertRaisesRegex(ValueError, "Unexpected file mode"):
                validate(before_prune=True)
            ota_zip.unlink()
            ota_zip.symlink_to(bootstrap / "source.tar.gz")
            with self.assertRaisesRegex(ValueError, "Unexpected file mode"):
                validate(before_prune=True)

            shutil.rmtree(bootstrap)
            with self.assertRaisesRegex(ValueError, "Pages root differs"):
                validate()
            (root / "index.html").write_bytes(checker.render_installer_index(
                (stable / "installer/index.html").read_bytes(), STABLE
            ))
            self.assertEqual(validate()["version"], STABLE)
            stub_asset = stable / "installer" / checker.INSTALLER["stub_assets"](checker.ESP_FLASHER_STUB_VERSION)[0]
            original_stub = stub_asset.read_bytes()
            stub_asset.write_bytes(b"tampered")
            with self.assertRaisesRegex(ValueError, "pinned SHA-256"):
                validate()
            stub_asset.write_bytes(original_stub)
            previous = root / "versions" / "0.7.58"
            self.release(previous, "0.7.58", "0.7.1")
            with self.assertRaisesRegex(ValueError, "Unexpected path"):
                validate()
            self.assertEqual(validate(before_prune=True)["version"], STABLE)
            shutil.rmtree(previous)
            self.release(previous, "0.7.58")
            with self.assertRaisesRegex(ValueError, "exactly one stable release"):
                validate()
            self.assertEqual(validate(before_prune=True)["version"], STABLE)
            (stable / "source.tar.gz").write_bytes(b"legacy")
            with self.assertRaisesRegex(ValueError, "Unexpected path"):
                validate()

    def test_public_root_renders_the_installer_with_versioned_assets(self):
        html = (ROOT / "installer/index.html").read_bytes()
        public = checker.render_installer_index(html, STABLE)
        self.assertIn(b'<title>Install supramatic-hcp-esp32</title>', public)
        self.assertIn(b'manifestPath: new URL("manifest.json", document.baseURI).href,', public)
        self.assertNotIn(b'http-equiv="refresh"', public)
        project = "https://example.test/supramatic-hcp-esp32/"
        base = urljoin(project, re.search(rb'<base href="([^"]+)">', public)[1].decode())
        self.assertEqual(urljoin(base, "manifest.json"), project + f"versions/{STABLE}/installer/manifest.json")
        self.assertEqual(urljoin(base, "./garage-icon.svg"), project + f"versions/{STABLE}/installer/garage-icon.svg")

    def test_source_provenance_checks_commit_ancestry_and_version(self):
        info = {"version": STABLE, "git_commit": self.commit}
        checker.validate_source_checkout(info, self.source_repo)
        with self.assertRaisesRegex(ValueError, "Published version differs"):
            checker.validate_source_checkout({"version": "0.7.60", "git_commit": self.commit}, self.source_repo)
        with self.assertRaisesRegex(ValueError, "not an ancestor"):
            checker.validate_source_checkout({"version": STABLE, "git_commit": "a" * 40}, self.source_repo)

    def test_archive_resume_current_exports_site_and_verified_payload(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            # Local copy of scripts/ + security key so archive-ota-site.sh verifies our fixture RSA signature.
            shutil.copytree(ROOT / "scripts", root / "scripts")
            shutil.copytree(self.fixture / "security", root / "security")

            bare = root / "remote.git"
            bare.mkdir()
            git(bare, "init", "--quiet", "--bare", "--template=")

            # Prepare source checkout on main with matching version.txt and commit.
            src = root / "source"
            src.mkdir()
            git(src, "init", "--quiet", "-b", "main", "--template=")
            (src / "LICENSE").write_text("Source fixture")
            (src / "version.txt").write_text(STABLE)
            git(src, "add", "LICENSE", "version.txt")
            git(src, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                "-c", "commit.gpgsign=false", "commit", "--quiet", "-m", "Release commit")
            main_sha = git(src, "rev-parse", "HEAD").decode().strip()
            git(src, "push", "--quiet", bare.as_uri(), "HEAD:refs/heads/main")

            # Prepare verified gh-pages archive matching main_sha and STABLE.
            pages = root / "pages"
            pages.mkdir()
            git(pages, "init", "--quiet", "-b", "gh-pages", "--template=")
            create_files(pages, checker.SITE_FILES)
            release_dir = pages / "versions" / STABLE
            self.release(release_dir, STABLE)
            # Rewrite release.json git_commit to match main_sha.
            rel_meta = json.loads((release_dir / "release.json").read_text())
            rel_meta["git_commit"] = main_sha
            (release_dir / "release.json").write_text(json.dumps(rel_meta))
            (pages / "latest.json").write_bytes((release_dir / "release.json").read_bytes())
            (pages / "stable.json").write_text(f'{{"version":"{STABLE}"}}\n')
            (pages / "index.html").write_bytes(
                checker.render_installer_index((release_dir / "installer/index.html").read_bytes(), STABLE)
            )
            git(pages, "add", "--all")
            git(pages, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                "-c", "commit.gpgsign=false", "commit", "--quiet", "-m", "Archive 0.7.59")
            pages_sha = git(pages, "rev-parse", "HEAD").decode().strip()
            git(pages, "push", "--quiet", bare.as_uri(), "HEAD:refs/heads/gh-pages")

            # Fake gh shim and git URL rewrite pointing to our local bare remote.
            bin_dir = root / "bin"
            bin_dir.mkdir()
            fake_gh = bin_dir / "gh"
            fake_gh.write_text(
                "#!/usr/bin/env bash\n"
                "if [[ \"$1\" == api && \"$2\" == repos/*/git/ref/heads/main ]]; then\n"
                f"  printf '%s\\n' \"{main_sha}\"\n"
                "  exit 0\n"
                "fi\n"
                "exit 0\n"
            )
            fake_gh.chmod(0o755)
            gitconfig = root / "gitconfig"
            gitconfig.write_text(f'[url "{bare.as_uri()}"]\n\tinsteadOf = https://github.com/owner/project.git\n')
            runner_temp = root / "runner-temp"
            runner_temp.mkdir()
            gh_output = root / "gh-output.txt"
            site_out = runner_temp / "ota-site"
            payload_out = runner_temp / "ota-download"

            env = {
                **os.environ,
                "PATH": f"{bin_dir}:{os.environ['PATH']}",
                "GIT_CONFIG_GLOBAL": str(gitconfig),
                "GIT_CONFIG_NOSYSTEM": "1",
                "GITHUB_REF": "refs/heads/main",
                "GITHUB_SHA": main_sha,
                "GITHUB_REPOSITORY": "owner/project",
                "GITHUB_OUTPUT": str(gh_output),
                "RUNNER_TEMP": str(runner_temp),
            }
            subprocess.run(
                ["bash", str(root / "scripts/archive-ota-site.sh"), "--resume-current",
                 str(site_out), str(payload_out)],
                cwd=src, env=env, check=True,
            )
            self.assertEqual(gh_output.read_text().strip(), f"pages_commit={pages_sha}")
            self.assertEqual(git(bare, "rev-parse", "refs/heads/gh-pages").decode().strip(), pages_sha)
            self.assertTrue((site_out / "latest.json").is_file())
            self.assertTrue((payload_out / "ota.zip").is_file())
            self.assertEqual(json.loads((payload_out / "release.json").read_text())["git_commit"], main_sha)

            # A maintenance (docs-only) commit on main with the same version.txt and zero firmware
            # input changes must still allow --resume-current to export the verified archived commit.
            (src / "README.md").write_text("maintenance note\n")
            git(src, "add", "README.md")
            git(src, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                "-c", "commit.gpgsign=false", "commit", "--quiet", "-m", "Maintenance commit")
            maint_sha = git(src, "rev-parse", "HEAD").decode().strip()
            fake_gh.write_text(
                "#!/usr/bin/env bash\n"
                "if [[ \"$1\" == api && \"$2\" == repos/*/git/ref/heads/main ]]; then\n"
                f"  printf '%s\\n' \"{maint_sha}\"\n"
                "  exit 0\n"
                "fi\n"
                "exit 0\n"
            )
            maint_payload = runner_temp / "payload-maint"
            subprocess.run(
                ["bash", str(root / "scripts/archive-ota-site.sh"), "--resume-current",
                 str(runner_temp / "site-maint"), str(maint_payload)],
                cwd=src, env={**env, "GITHUB_SHA": maint_sha}, check=True,
            )
            self.assertEqual(json.loads((maint_payload / "release.json").read_text())["git_commit"], main_sha)

            # A shallow main checkout (CI default fetch-depth=1) must unshallow refs/heads/main
            # and verify ancestry cleanly during --resume-current after a maintenance commit.
            git(src, "push", "--quiet", bare.as_uri(), "HEAD:refs/heads/main")
            shallow_src = root / "source-shallow"
            git(root, "clone", "--quiet", "--depth=1", "--branch", "main", bare.as_uri(), str(shallow_src))
            self.assertEqual(git(shallow_src, "rev-parse", "--is-shallow-repository").decode().strip(), "true")
            shallow_payload = runner_temp / "payload-shallow"
            subprocess.run(
                ["bash", str(root / "scripts/archive-ota-site.sh"), "--resume-current",
                 str(runner_temp / "site-shallow"), str(shallow_payload)],
                cwd=shallow_src, env={**env, "GITHUB_SHA": maint_sha}, check=True,
            )
            self.assertEqual(git(shallow_src, "rev-parse", "--is-shallow-repository").decode().strip(), "false")
            self.assertEqual(json.loads((shallow_payload / "release.json").read_text())["git_commit"], main_sha)

            # A firmware-relevant change without a version bump must fail --resume-current.
            (src / "main").mkdir()
            (src / "main/app_main.cpp").write_text("int main() { return 0; }\n")
            git(src, "add", "main/app_main.cpp")
            git(src, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                "-c", "commit.gpgsign=false", "commit", "--quiet", "-m", "Firmware change")
            fw_sha = git(src, "rev-parse", "HEAD").decode().strip()
            fake_gh.write_text(
                "#!/usr/bin/env bash\n"
                "if [[ \"$1\" == api && \"$2\" == repos/*/git/ref/heads/main ]]; then\n"
                f"  printf '%s\\n' \"{fw_sha}\"\n"
                "  exit 0\n"
                "fi\n"
                "exit 0\n"
            )
            res_fw = subprocess.run(
                ["bash", str(root / "scripts/archive-ota-site.sh"), "--resume-current",
                 str(runner_temp / "site-fw"), str(runner_temp / "payload-fw")],
                cwd=src, env={**env, "GITHUB_SHA": fw_sha}, capture_output=True, text=True,
            )
            self.assertNotEqual(res_fw.returncode, 0)

            # A newer commit on main without an updated archive must fail --resume-current.
            (src / "version.txt").write_text("0.7.60")
            git(src, "add", "version.txt")
            git(src, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                "-c", "commit.gpgsign=false", "commit", "--quiet", "-m", "Bump version")
            newer_sha = git(src, "rev-parse", "HEAD").decode().strip()
            fake_gh.write_text(
                "#!/usr/bin/env bash\n"
                "if [[ \"$1\" == api && \"$2\" == repos/*/git/ref/heads/main ]]; then\n"
                f"  printf '%s\\n' \"{newer_sha}\"\n"
                "  exit 0\n"
                "fi\n"
                "exit 0\n"
            )
            res = subprocess.run(
                ["bash", str(root / "scripts/archive-ota-site.sh"), "--resume-current",
                 str(runner_temp / "site2"), str(runner_temp / "payload2")],
                cwd=src, env={**env, "GITHUB_SHA": newer_sha}, capture_output=True, text=True,
            )
            self.assertNotEqual(res.returncode, 0)

    def write_valid_installer_manifests(self, installer_dir, version):
        binaries = sorted([*checker.INSTALLER["PARTS"].values(), checker.INSTALLER["APP"]])
        manifest = {
            "name": "supramatic-hcp-esp32",
            "version": version,
            "board": "atoms3_lite_a131",
            "new_install_prompt_erase": True,
            "firmware_profile": "homekit_matter",
            "provenance": {"app_sha256": sha((installer_dir / checker.INSTALLER["APP"]).read_bytes())},
            "builds": [{"chipFamily": "ESP32-S3", "parts": []}],
        }
        raw_manifest = (json.dumps(manifest, separators=(",", ":")) + "\n").encode("utf-8")
        (installer_dir / "manifest.json").write_bytes(raw_manifest)
        index = {
            "schema_version": 1,
            "manifest_sha256": sha(raw_manifest),
            "artifacts": [
                {
                    "path": name,
                    "size": len((installer_dir / name).read_bytes()),
                    "sha256": sha((installer_dir / name).read_bytes()),
                }
                for name in binaries
            ],
        }
        (installer_dir / "artifacts.json").write_text(json.dumps(index, indent=2) + "\n", encoding="utf-8")

    def test_archive_redeploy_current_refreshes_static_installer_and_preserves_signed_firmware(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            shutil.copytree(ROOT / "scripts", root / "scripts")
            shutil.copytree(self.fixture / "security", root / "security")

            bare = root / "remote.git"
            bare.mkdir()
            git(bare, "init", "--quiet", "--bare", "--template=")

            # Initial release commit on main (STABLE), followed by an installer-only commit.
            src = root / "source"
            src.mkdir()
            git(src, "init", "--quiet", "-b", "main", "--template=")
            shutil.copyfile(ROOT / "LICENSE", src / "LICENSE")
            (src / "version.txt").write_text(STABLE)
            git(src, "add", "LICENSE", "version.txt")
            git(src, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                "-c", "commit.gpgsign=false", "commit", "--quiet", "-m", "Release commit")
            release_sha = git(src, "rev-parse", "HEAD").decode().strip()

            shutil.copytree(ROOT / "installer", src / "installer")
            git(src, "add", "installer")
            git(src, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                "-c", "commit.gpgsign=false", "commit", "--quiet", "-m", "Replace web flasher")
            head_sha = git(src, "rev-parse", "HEAD").decode().strip()
            git(src, "push", "--quiet", bare.as_uri(), "HEAD:refs/heads/main")

            # Prepare legacy gh-pages archive (0.7.59 with retired esptool-js-0.7.1).
            pages = root / "pages"
            pages.mkdir()
            git(pages, "init", "--quiet", "-b", "gh-pages", "--template=")
            create_files(pages, checker.SITE_FILES)
            release_dir = pages / "versions" / STABLE
            self.release(release_dir, STABLE, legacy_esptool_version="0.7.1")
            self.write_valid_installer_manifests(release_dir / "installer", STABLE)
            rel_meta = json.loads((release_dir / "release.json").read_text())
            rel_meta["git_commit"] = release_sha
            (release_dir / "release.json").write_text(json.dumps(rel_meta))
            (pages / "latest.json").write_bytes((release_dir / "release.json").read_bytes())
            (pages / "stable.json").write_text(f'{{"version":"{STABLE}"}}\n')
            (pages / "index.html").write_bytes(
                checker.render_installer_index((release_dir / "installer/index.html").read_bytes(), STABLE)
            )
            preserved_rel_paths = [
                "ota.zip",
                "release.json",
                "ota-artifact.json",
                "ota-artifact.sig",
                checker.app_filename(STABLE),
                *(f"installer/{name}" for name in checker.INSTALLER["PRESERVED_ARTIFACTS"]),
            ]
            before_bytes = {rel: (release_dir / rel).read_bytes() for rel in preserved_rel_paths}

            git(pages, "add", "--all")
            git(pages, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                "-c", "commit.gpgsign=false", "commit", "--quiet", "-m", "Archive legacy 0.7.59")
            legacy_pages_sha = git(pages, "rev-parse", "HEAD").decode().strip()
            git(pages, "push", "--quiet", bare.as_uri(), "HEAD:refs/heads/gh-pages")

            bin_dir = root / "bin"
            bin_dir.mkdir()
            fake_gh = bin_dir / "gh"
            fake_gh.write_text(
                "#!/usr/bin/env bash\n"
                "if [[ \"$1\" == api && \"$2\" == repos/*/git/ref/heads/main ]]; then\n"
                f"  printf '%s\\n' \"{head_sha}\"\n"
                "  exit 0\n"
                "fi\n"
                "exit 0\n"
            )
            fake_gh.chmod(0o755)
            gitconfig = root / "gitconfig"
            gitconfig.write_text(f'[url "{bare.as_uri()}"]\n\tinsteadOf = https://github.com/owner/project.git\n')
            runner_temp = root / "runner-temp"
            runner_temp.mkdir()
            gh_output = root / "gh-output.txt"
            site_out = runner_temp / "ota-site"

            env = {
                **os.environ,
                "PATH": f"{bin_dir}:{os.environ['PATH']}",
                "GIT_CONFIG_GLOBAL": str(gitconfig),
                "GIT_CONFIG_NOSYSTEM": "1",
                "GITHUB_REF": "refs/heads/main",
                "GITHUB_SHA": head_sha,
                "GITHUB_REPOSITORY": "owner/project",
                "GITHUB_OUTPUT": str(gh_output),
                "RUNNER_TEMP": str(runner_temp),
            }
            subprocess.run(
                ["bash", str(root / "scripts/archive-ota-site.sh"), "--redeploy-current", str(site_out)],
                cwd=src, env=env, check=True,
            )
            new_pages_sha = git(bare, "rev-parse", "refs/heads/gh-pages").decode().strip()
            self.assertNotEqual(new_pages_sha, legacy_pages_sha)
            self.assertEqual(gh_output.read_text().strip(), f"pages_commit={new_pages_sha}")

            out_release = site_out / "versions" / STABLE
            for rel, expected in before_bytes.items():
                self.assertEqual((out_release / rel).read_bytes(), expected, f"changed preserved artifact: {rel}")

            # Retired esptool-js assets must be removed and current standalone flasher assets installed.
            self.assertFalse((out_release / "installer/vendor/esptool-js-0.7.1.bundle.js").exists())
            self.assertTrue((out_release / "installer/esp-serial-flasher.mjs").is_file())
            stub_rel = checker.INSTALLER["stub_assets"](checker.ESP_FLASHER_STUB_VERSION)[0]
            self.assertEqual(
                sha((out_release / "installer" / stub_rel).read_bytes()),
                checker.INSTALLER["ESP_FLASHER_STUB_ESP32S3_SHA256"],
            )
            installer_page = (out_release / "installer/index.html").read_text(encoding="utf-8")
            self.assertIn('data-install-mode="public"', installer_page)
            self.assertNotIn('data-install-mode="local"', installer_page)
            self.assertNotIn("esptool-js", installer_page)
            root_index = (site_out / "index.html").read_text(encoding="utf-8")
            self.assertIn(f'<base href="versions/{STABLE}/installer/">', root_index)
            self.assertNotIn("esptool-js", root_index)

            # A second --redeploy-current with no changes must be idempotent (no new gh-pages commit).
            gh_output2 = root / "gh-output2.txt"
            subprocess.run(
                ["bash", str(root / "scripts/archive-ota-site.sh"), "--redeploy-current",
                 str(runner_temp / "ota-site-2")],
                cwd=src, env={**env, "GITHUB_OUTPUT": str(gh_output2)}, check=True,
            )
            self.assertEqual(git(bare, "rev-parse", "refs/heads/gh-pages").decode().strip(), new_pages_sha)
            self.assertEqual(gh_output2.read_text().strip(), f"pages_commit={new_pages_sha}")

    def test_archive_accepts_retired_esp_flasher_stub_only_before_pruning(self):
        legacy_stub_version = "1.5.0"
        legacy_stub_bytes = b'{"entry":1,"text":"AA==","text_start":1,"data":"AA==","data_start":2}\n'
        with tempfile.TemporaryDirectory() as temporary, patch.dict(
            checker.LEGACY_STUB_SHA256, {legacy_stub_version: sha(legacy_stub_bytes)}
        ):
            root = Path(temporary)

            def validate(*, before_prune=False):
                git(root, "add", "--all")
                return checker.validate_tree(
                    root, git(root, "write-tree").decode().strip(), before_prune=before_prune
                )

            git(root, "init", "--quiet", "--template=")
            create_files(root, checker.SITE_FILES)
            stable = root / "versions" / STABLE
            self.release(
                stable,
                STABLE,
                legacy_stub_version=legacy_stub_version,
                legacy_stub_bytes=legacy_stub_bytes,
            )
            (root / "latest.json").write_bytes((stable / "release.json").read_bytes())
            (root / "stable.json").write_text(f'{{"version":"{STABLE}"}}\n')
            (root / "index.html").write_bytes(
                checker.render_installer_index((stable / "installer/index.html").read_bytes(), STABLE)
            )

            # Accepted strictly before pruning so archive-ota-site.sh can migrate gh-pages.
            self.assertEqual(validate(before_prune=True)["version"], STABLE)
            # Post-prune validation must still require the current pinned esp-flasher-stub.
            with self.assertRaisesRegex(ValueError, "Unexpected path"):
                validate(before_prune=False)

            # Tampered retired stub bytes must fail closed even before pruning.
            legacy_stub_asset = stable / "installer" / checker.INSTALLER["stub_assets"](legacy_stub_version)[0]
            legacy_stub_asset.write_bytes(b"tampered")
            with self.assertRaisesRegex(ValueError, "pinned SHA-256"):
                validate(before_prune=True)
            legacy_stub_asset.write_bytes(legacy_stub_bytes)

            # Mismatched notice links must fail closed before pruning.
            index = stable / "installer/index.html"
            index.write_text(installer_html(stub_version=checker.ESP_FLASHER_STUB_VERSION))
            with self.assertRaisesRegex(ValueError, "pinned esp-flasher-stub notices"):
                validate(before_prune=True)
            index.write_text(installer_html(stub_version=legacy_stub_version))

            # Mixing retired and current stub assets must fail closed before pruning.
            stray_current = stable / "installer" / checker.INSTALLER["stub_assets"](checker.ESP_FLASHER_STUB_VERSION)[0]
            stray_current.write_bytes(b"stray")
            with self.assertRaisesRegex(ValueError, "Incomplete or unexpected OTA Pages archive assets"):
                validate(before_prune=True)
            stray_current.unlink()

    def test_archive_redeploy_current_migrates_retired_esp_flasher_stub(self):
        legacy_stub_version = "1.5.0"
        legacy_stub_bytes = b'{"entry":1,"text":"AA==","text_start":1,"data":"AA==","data_start":2}\n'
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            shutil.copytree(ROOT / "scripts", root / "scripts")
            shutil.copytree(self.fixture / "security", root / "security")
            # Bind the temp copy's retired 1.5.0 pin to the synthetic fixture bytes so the
            # real archive-ota-site.sh subprocess exercises the full before/after migration.
            checker_copy = root / "scripts/check-ota-site.py"
            checker_text = checker_copy.read_text(encoding="utf-8")
            old_pin = checker.LEGACY_STUB_SHA256[legacy_stub_version]
            self.assertIn(old_pin, checker_text)
            checker_copy.write_text(
                checker_text.replace(old_pin, sha(legacy_stub_bytes), 1), encoding="utf-8"
            )

            bare = root / "remote.git"
            bare.mkdir()
            git(bare, "init", "--quiet", "--bare", "--template=")

            src = root / "source"
            src.mkdir()
            git(src, "init", "--quiet", "-b", "main", "--template=")
            shutil.copyfile(ROOT / "LICENSE", src / "LICENSE")
            (src / "version.txt").write_text(STABLE)
            git(src, "add", "LICENSE", "version.txt")
            git(src, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                "-c", "commit.gpgsign=false", "commit", "--quiet", "-m", "Release commit")
            release_sha = git(src, "rev-parse", "HEAD").decode().strip()

            shutil.copytree(ROOT / "installer", src / "installer")
            git(src, "add", "installer")
            git(src, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                "-c", "commit.gpgsign=false", "commit", "--quiet", "-m", "Re-vendor esp-flasher-stub")
            head_sha = git(src, "rev-parse", "HEAD").decode().strip()
            git(src, "push", "--quiet", bare.as_uri(), "HEAD:refs/heads/main")

            pages = root / "pages"
            pages.mkdir()
            git(pages, "init", "--quiet", "-b", "gh-pages", "--template=")
            create_files(pages, checker.SITE_FILES)
            release_dir = pages / "versions" / STABLE
            self.release(
                release_dir,
                STABLE,
                legacy_stub_version=legacy_stub_version,
                legacy_stub_bytes=legacy_stub_bytes,
            )
            self.write_valid_installer_manifests(release_dir / "installer", STABLE)
            rel_meta = json.loads((release_dir / "release.json").read_text())
            rel_meta["git_commit"] = release_sha
            (release_dir / "release.json").write_text(json.dumps(rel_meta))
            (pages / "latest.json").write_bytes((release_dir / "release.json").read_bytes())
            (pages / "stable.json").write_text(f'{{"version":"{STABLE}"}}\n')
            (pages / "index.html").write_bytes(
                checker.render_installer_index((release_dir / "installer/index.html").read_bytes(), STABLE)
            )
            preserved_rel_paths = [
                "ota.zip",
                "release.json",
                "ota-artifact.json",
                "ota-artifact.sig",
                checker.app_filename(STABLE),
                *(f"installer/{name}" for name in checker.INSTALLER["PRESERVED_ARTIFACTS"]),
            ]
            before_bytes = {rel: (release_dir / rel).read_bytes() for rel in preserved_rel_paths}

            git(pages, "add", "--all")
            git(pages, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                "-c", "commit.gpgsign=false", "commit", "--quiet", "-m", "Archive 0.7.59 with 1.5.0 stub")
            git(pages, "push", "--quiet", bare.as_uri(), "HEAD:refs/heads/gh-pages")

            bin_dir = root / "bin"
            bin_dir.mkdir()
            fake_gh = bin_dir / "gh"
            fake_gh.write_text(
                "#!/usr/bin/env bash\n"
                "if [[ \"$1\" == api && \"$2\" == repos/*/git/ref/heads/main ]]; then\n"
                f"  printf '%s\\n' \"{head_sha}\"\n"
                "  exit 0\n"
                "fi\n"
                "exit 0\n"
            )
            fake_gh.chmod(0o755)
            gitconfig = root / "gitconfig"
            gitconfig.write_text(f'[url "{bare.as_uri()}"]\n\tinsteadOf = https://github.com/owner/project.git\n')
            runner_temp = root / "runner-temp"
            runner_temp.mkdir()
            gh_output = root / "gh-output.txt"
            site_out = runner_temp / "ota-site"

            env = {
                **os.environ,
                "PATH": f"{bin_dir}:{os.environ['PATH']}",
                "GIT_CONFIG_GLOBAL": str(gitconfig),
                "GIT_CONFIG_NOSYSTEM": "1",
                "GITHUB_REF": "refs/heads/main",
                "GITHUB_SHA": head_sha,
                "GITHUB_REPOSITORY": "owner/project",
                "GITHUB_OUTPUT": str(gh_output),
                "RUNNER_TEMP": str(runner_temp),
            }
            subprocess.run(
                ["bash", str(root / "scripts/archive-ota-site.sh"), "--redeploy-current", str(site_out)],
                cwd=src, env=env, check=True,
            )

            out_release = site_out / "versions" / STABLE
            for rel, expected in before_bytes.items():
                self.assertEqual((out_release / rel).read_bytes(), expected, f"changed preserved artifact: {rel}")
            for retired in checker.INSTALLER["stub_assets"](legacy_stub_version):
                self.assertFalse((out_release / "installer" / retired).exists(), retired)
            current_stub = checker.INSTALLER["stub_assets"](checker.ESP_FLASHER_STUB_VERSION)[0]
            self.assertEqual(
                sha((out_release / "installer" / current_stub).read_bytes()),
                checker.INSTALLER["ESP_FLASHER_STUB_ESP32S3_SHA256"],
            )

    def test_refresh_static_installer_fails_closed_on_corrupted_artifacts_or_symlinks(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            site = root / "installer"
            site.mkdir()
            for name in checker.INSTALLER["PRESERVED_ARTIFACTS"]:
                (site / name).write_bytes(b"bin-" + name.encode("ascii"))
            self.write_valid_installer_manifests(site, STABLE)
            (site / "index.html").write_text("old-page", encoding="utf-8")

            # Tampered binary must fail and leave existing directory intact.
            app_path = site / checker.INSTALLER["APP"]
            original_app = app_path.read_bytes()
            app_path.write_bytes(original_app + b"tampered")
            with self.assertRaisesRegex(ValueError, "preserved firmware artifact mismatch"):
                checker.INSTALLER["refresh_static_installer"](site, source_root=ROOT)
            self.assertEqual((site / "index.html").read_text(encoding="utf-8"), "old-page")
            app_path.write_bytes(original_app)

            # Tampered manifest.json must fail.
            manifest_path = site / "manifest.json"
            original_manifest = manifest_path.read_bytes()
            manifest_path.write_bytes(original_manifest + b" ")
            with self.assertRaisesRegex(ValueError, "preserved manifest.json differs"):
                checker.INSTALLER["refresh_static_installer"](site, source_root=ROOT)
            manifest_path.write_bytes(original_manifest)

            # Symlinked static asset in source checkout must fail closed and preserve target directory.
            fake_src = root / "src"
            shutil.copytree(ROOT / "installer", fake_src / "installer")
            shutil.copyfile(ROOT / "LICENSE", fake_src / "LICENSE")
            linked = fake_src / "installer/web-installer.mjs"
            outside = root / "outside.mjs"
            outside.write_text("export {};\n", encoding="utf-8")
            linked.unlink()
            linked.symlink_to(outside)
            with self.assertRaisesRegex(ValueError, "missing or linked installer asset"):
                checker.INSTALLER["refresh_static_installer"](site, source_root=fake_src)
            self.assertEqual((site / "index.html").read_text(encoding="utf-8"), "old-page")

            # Symlinked target directory must fail closed.
            site_link = root / "installer-link"
            site_link.symlink_to(site)
            with self.assertRaisesRegex(ValueError, "missing or linked installer directory"):
                checker.INSTALLER["refresh_static_installer"](site_link, source_root=ROOT)

            # Symlinked preserved artifact inside site must fail closed.
            outside_bin = root / "outside.bin"
            outside_bin.write_bytes(original_app)
            app_path.unlink()
            app_path.symlink_to(outside_bin)
            with self.assertRaisesRegex(ValueError, "missing or linked preserved installer artifact"):
                checker.INSTALLER["refresh_static_installer"](site, source_root=ROOT)
            app_path.unlink()
            app_path.write_bytes(original_app)

            # Malformed artifacts.json (bool schema_version or non-string path) must fail with ValueError.
            artifacts_path = site / "artifacts.json"
            original_artifacts = artifacts_path.read_text(encoding="utf-8")
            parsed = json.loads(original_artifacts)
            parsed["schema_version"] = True
            artifacts_path.write_text(json.dumps(parsed), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "unsupported preserved artifacts.json schema"):
                checker.INSTALLER["refresh_static_installer"](site, source_root=ROOT)

            parsed = json.loads(original_artifacts)
            parsed["artifacts"][0]["path"] = None
            artifacts_path.write_text(json.dumps(parsed), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "expected firmware binaries"):
                checker.INSTALLER["refresh_static_installer"](site, source_root=ROOT)
            artifacts_path.write_text(original_artifacts, encoding="utf-8")


if __name__ == "__main__":
    unittest.main()
