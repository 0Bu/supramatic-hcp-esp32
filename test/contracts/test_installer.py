import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("serve_installer", ROOT / "scripts" / "serve-installer.py")
serve_installer = importlib.util.module_from_spec(spec)
spec.loader.exec_module(serve_installer)


class InstallerAssemblyTests(unittest.TestCase):
    def fake_build(self, directory, flash_files=None, project="supramatic-hcp-esp32"):
        build = Path(directory) / "build"
        (build / "bootloader").mkdir(parents=True)
        (build / "partition_table").mkdir()
        files = {"bootloader/bootloader.bin": b"\xe9boot", "partition_table/partition-table.bin": b"table",
                 "ota_data_initial.bin": b"\xff" * 16, "supramatic-hcp-esp32.bin": b"\xe9app-image"}
        for name, data in files.items():
            (build / name).write_bytes(data)
        (build / "project_description.json").write_text(json.dumps({
            "project_name": project, "target": "esp32s3", "app_bin": "supramatic-hcp-esp32.bin",
            "project_version": "0.2.10-setup"}))
        (build / "flasher_args.json").write_text(json.dumps({"flash_files": flash_files or {
            "0x0": "bootloader/bootloader.bin", "0x8000": "partition_table/partition-table.bin",
            "0x20000": "ota_data_initial.bin", "0x80000": "supramatic-hcp-esp32.bin"}}))
        return build, files

    def test_offer_is_derived_from_build_metadata_in_the_donor_feed_format(self):
        with tempfile.TemporaryDirectory() as directory:
            build, files = self.fake_build(directory)
            site = Path(directory) / "site"
            manifest = serve_installer.assemble("atoms3_lite_a131", build, site, check_board=False)
            raw = (site / "manifest.json").read_bytes()
            self.assertEqual(json.loads(raw), manifest)
            self.assertLessEqual(len(raw), 1024)  # the page reads manifest.json with a 1 KiB cap
            self.assertEqual((manifest["name"], manifest["version"], manifest["board"]),
                             ("supramatic-hcp-esp32", "0.2.10-setup", "atoms3_lite_a131"))
            self.assertIs(manifest["new_install_prompt_erase"], True)
            self.assertEqual(manifest["provenance"]["app_sha256"],
                             hashlib.sha256(files["supramatic-hcp-esp32.bin"]).hexdigest())
            self.assertEqual([(p["path"], p["offset"]) for p in manifest["builds"][0]["parts"]],
                             [("supramatic-hcp-esp32-web-bootloader.bin", 0),
                              ("supramatic-hcp-esp32-web-partition-table.bin", 0x8000),
                              ("supramatic-hcp-esp32.bin", 0x80000),
                              ("supramatic-hcp-esp32-web-ota_data_initial.bin", 0x20000)])
            index = json.loads((site / "artifacts.json").read_text())
            self.assertEqual(index["manifest_sha256"], hashlib.sha256(raw).hexdigest())
            for entry in index["artifacts"]:
                data = (site / entry["path"]).read_bytes()
                self.assertEqual((len(data), hashlib.sha256(data).hexdigest()), (entry["size"], entry["sha256"]))
            for asset in ("index.html", "esp-serial-flasher.mjs", "web-installer.mjs", "serial-port-release.mjs",
                          "garage-icon.svg", "vendor/esp-flasher-stub-1.5.0-esp32s3.json",
                          "vendor/esp-flasher-stub-1.5.0.LICENSE-APACHE",
                          "vendor/esp-flasher-stub-1.5.0.LICENSE-MIT"):
                self.assertTrue((site / asset).is_file(), asset)
            # HomeKit codes and Wi-Fi passwords remain on the device. Matter's physical-USB
            # onboarding code is rendered locally, with the unchanged licensed QR library.
            self.assertTrue((site / "matter-setup.mjs").is_file())
            self.assertTrue((site / "setup-card.mjs").is_file())
            self.assertTrue((site / "vendor/qrcode-generator-2.0.4.mjs").is_file())
            for removed in ("provisioning.mjs", "improv.mjs"):
                self.assertFalse((site / removed).exists(), removed)

    def test_offer_records_the_explicit_setup_profile(self):
        # The profile is tied to the signed bundle/actual graph in real assembly.
        # Preserve it in the hashed manifest so a standalone offer cannot be
        # mistaken for the Matter-enabled setup flow during local delivery.
        for profile in ("homekit", "homekit_matter"):
            with self.subTest(profile=profile), tempfile.TemporaryDirectory() as directory:
                build, _ = self.fake_build(directory)
                site = Path(directory) / "site"
                manifest = serve_installer.assemble("atoms3_lite_a131", build, site,
                                                   check_board=False, profile=profile)
                self.assertEqual(manifest["firmware_profile"], profile)
                self.assertEqual(json.loads((site / "manifest.json").read_text())["firmware_profile"], profile)
                self.assertLessEqual((site / "manifest.json").stat().st_size, 1024)
        with tempfile.TemporaryDirectory() as directory:
            build, _ = self.fake_build(directory)
            with self.assertRaisesRegex(ValueError, "unsupported firmware profile"):
                serve_installer.assemble("atoms3_lite_a131", build, Path(directory) / "site",
                                         check_board=False, profile="unknown")

    def test_signed_build_cannot_offer_the_unsigned_application(self):
        with tempfile.TemporaryDirectory() as directory:
            build, _ = self.fake_build(directory)
            (build/'sdkconfig').write_text('CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT=y\n')
            site=Path(directory)/'site'
            for profile in ('homekit', 'homekit_matter'):
                with self.subTest(profile=profile), self.assertRaisesRegex(ValueError, 'verified signed OTA bundle'):
                    serve_installer.assemble('atoms3_lite_a131',build,site,check_board=False,profile=profile)
                self.assertFalse(site.exists())

    def test_public_installer_requires_a_signed_product_bundle(self):
        with tempfile.TemporaryDirectory() as directory:
            build, _ = self.fake_build(directory)
            site = Path(directory) / "installer"
            with self.assertRaisesRegex(ValueError, "verified signed homekit_matter build"):
                serve_installer.assemble_public("atoms3_lite_a131", build, site, None, "homekit_matter")
            self.assertFalse(site.exists())

    def test_public_installer_copies_only_verified_parts_and_known_assets(self):
        with tempfile.TemporaryDirectory() as directory:
            project = Path(directory).resolve()
            shutil.copytree(ROOT / "installer", project / "installer")
            shutil.copyfile(ROOT / "LICENSE", project / "LICENSE")
            (project / "installer" / "local-only.txt").write_text("synthetic excluded extra")
            build, files = self.fake_build(directory)
            (build / "sdkconfig").write_text("CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT=y\n")
            description = build / "project_description.json"
            description.write_text(json.dumps({**json.loads(description.read_text()), "project_version": "0.7.59"}))
            bundle = project / "signed"
            bundle.mkdir()
            unsigned = files["supramatic-hcp-esp32.bin"]
            signed = unsigned + b"synthetic-signature"
            (bundle / "signed-app.bin").write_bytes(signed)
            initial = b"verified OTA baseline"
            (bundle / "ota-data-initial.bin").write_bytes(initial)
            (bundle / "ota-artifact.json").write_text(json.dumps({
                "file": "signed-app.bin", "version": "0.7.59", "profile": "homekit_matter",
                "unsigned_bytes": len(unsigned), "sha256": hashlib.sha256(signed).hexdigest(),
                "partition_table_sha256": hashlib.sha256(files["partition_table/partition-table.bin"]).hexdigest(),
                "bootloader_sha256": hashlib.sha256(files["bootloader/bootloader.bin"]).hexdigest(),
                "initial_otadata_sha256": hashlib.sha256(initial).hexdigest(),
            }))
            release = project / "release"
            release.mkdir()
            site = release / "installer"
            operations = []
            run = subprocess.run

            def sdk_boundary(command, *, check):
                if command[0] == str(project / "scripts" / "matter-docker.sh"):
                    operations.append(command[2:])
                    return subprocess.CompletedProcess(command, 0)
                return run([command[0], str(ROOT / "scripts/check-web-installer-plan.py"),
                            command[2], str(ROOT / "partitions.csv")], check=check)

            with patch.object(serve_installer, "ROOT", project), patch.object(subprocess, "run", sdk_boundary):
                offer = serve_installer.assemble_public("atoms3_lite_a131", build, site, bundle, "homekit_matter")
                with self.assertRaisesRegex(FileExistsError, "output already exists"):
                    serve_installer.assemble_public("atoms3_lite_a131", build, site, bundle, "homekit_matter")

            self.assertEqual(operations, [
                ["scripts/check-target-build.py", "homekit_matter", "--board", "atoms3_lite_a131", "--build-dir", "build"],
                ["scripts/verify-ota-artifact.py", "signed"],
            ])
            self.assertEqual(offer["version"], "0.7.59")
            self.assertEqual(offer["provenance"]["app_sha256"], hashlib.sha256(signed).hexdigest())
            self.assertEqual((site / "supramatic-hcp-esp32.bin").read_bytes(), signed)
            self.assertEqual((site / "supramatic-hcp-esp32-web-ota_data_initial.bin").read_bytes(), initial)
            self.assertFalse((site / "local-only.txt").exists())
            self.assertTrue((site / "LICENSE").is_file())
            stub_json = (site / "vendor/esp-flasher-stub-1.5.0-esp32s3.json").read_bytes()
            self.assertEqual(hashlib.sha256(stub_json).hexdigest(), serve_installer.ESP_FLASHER_STUB_ESP32S3_SHA256)
            self.assertTrue((site / "vendor/esp-flasher-stub-1.5.0.LICENSE-APACHE").is_file())
            self.assertTrue((site / "vendor/esp-flasher-stub-1.5.0.LICENSE-MIT").is_file())
            self.assertFalse((site / "vendor/esptool-js-0.7.0.bundle.js").exists())
            self.assertFalse((site / "vendor/esptool-js-0.7.1.bundle.js").exists())
            self.assertFalse((site / "vendor/esptool-js-0.8.1.bundle.js").exists())
            page = (site / "index.html").read_text()
            self.assertIn('data-install-mode="public"', page)
            self.assertIn('href="./LICENSE"', page)
            self.assertNotIn('href="../source.tar.gz"', page)
            self.assertNotIn('installer-source', page)
            self.assertNotIn('href="../ota.zip"', page)
            self.assertEqual([path.name for path in release.iterdir()], ["installer"])

    def test_foreign_or_incomplete_builds_are_rejected(self):
        cases = [
            ({"0x0": "bootloader/bootloader.bin", "0x8000": "partition_table/partition-table.bin",
              "0x20000": "ota_data_initial.bin", "0x80000": "supramatic-hcp-esp32.bin",
              "0x9000": "nvs.bin"}, "supramatic-hcp-esp32"),
            ({"0x0": "bootloader/bootloader.bin", "0x8000": "partition_table/partition-table.bin",
              "0x80000": "supramatic-hcp-esp32.bin"}, "supramatic-hcp-esp32"),
            (None, "tesla-key-esp32"),
        ]
        for flash_files, project in cases:
            with tempfile.TemporaryDirectory() as directory:
                build, _ = self.fake_build(directory, flash_files, project)
                with self.assertRaises(ValueError):
                    serve_installer.assemble("atoms3_lite_a131", build, Path(directory) / "site",
                                             check_board=False)
        for board in ("autodetect", "xiao_esp32s3_bench"):
            with tempfile.TemporaryDirectory() as directory:
                build, _ = self.fake_build(directory)
                with self.assertRaises(ValueError):
                    serve_installer.assemble(board, build, Path(directory) / "site", check_board=False)
                with self.assertRaises(ValueError):
                    serve_installer.build_dir(board)

    def test_local_assemble_preserves_existing_site_on_plan_check_failure(self):
        with tempfile.TemporaryDirectory() as directory:
            build, _ = self.fake_build(directory)
            site = Path(directory) / "site"
            site.mkdir()
            sentinel = site / "keep.txt"
            sentinel.write_text("previous installer\n")
            with patch.object(
                subprocess,
                "run",
                side_effect=subprocess.CalledProcessError(1, ["check-web-installer-plan.py"]),
            ):
                with self.assertRaises(subprocess.CalledProcessError):
                    serve_installer.assemble(
                        "atoms3_lite_a131", build, site, check_board=False
                    )
            self.assertEqual(sentinel.read_text(), "previous installer\n")
            leftovers = [p for p in Path(directory).iterdir() if p.name.startswith(".installer-stage-")]
            self.assertEqual(leftovers, [])

    def test_verify_vendored_stub_fails_closed_on_renovate_version_bump(self):
        with tempfile.TemporaryDirectory() as directory:
            repo = Path(directory)
            shutil.copytree(ROOT / "installer", repo / "installer")
            (repo / "scripts").mkdir()
            (repo / "LICENSES").mkdir()
            script = repo / "scripts/verify-vendored-stub.sh"
            shutil.copyfile(ROOT / "scripts/verify-vendored-stub.sh", script)
            script.chmod(0o755)
            shutil.copyfile(ROOT / "scripts/serve-installer.py", repo / "scripts/serve-installer.py")
            shutil.copyfile(
                ROOT / "LICENSES/esp-flasher-stub-Apache-2.0-OR-MIT.txt",
                repo / "LICENSES/esp-flasher-stub-Apache-2.0-OR-MIT.txt",
            )

            ok = subprocess.run(["bash", str(script)], capture_output=True, text=True)
            self.assertEqual(ok.returncode, 0, ok.stderr)

            bumped = script.read_text().replace(
                f"\nversion={serve_installer.ESP_FLASHER_STUB_VERSION}\n",
                "\nversion=9.9.9\n",
                1,
            )
            self.assertIn("\nversion=9.9.9\n", bumped)
            script.write_text(bumped)
            failed = subprocess.run(["bash", str(script)], capture_output=True, text=True)
            self.assertNotEqual(failed.returncode, 0)


if __name__ == "__main__":
    unittest.main()
