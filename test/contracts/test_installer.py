import hashlib
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest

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
                              ("supramatic-hcp-esp32-web-ota_data_initial.bin", 0x20000),
                              ("supramatic-hcp-esp32.bin", 0x80000)])
            index = json.loads((site / "artifacts.json").read_text())
            self.assertEqual(index["manifest_sha256"], hashlib.sha256(raw).hexdigest())
            for entry in index["artifacts"]:
                data = (site / entry["path"]).read_bytes()
                self.assertEqual((len(data), hashlib.sha256(data).hexdigest()), (entry["size"], entry["sha256"]))
            for asset in ("index.html", "web-installer.mjs", "serial-port-release.mjs", "garage-icon.svg",
                          "vendor/esptool-js-0.7.0.bundle.js", "vendor/esptool-js-0.7.0.LICENSE"):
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


if __name__ == "__main__":
    unittest.main()
