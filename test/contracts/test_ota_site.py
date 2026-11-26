import importlib.util
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("check_ota_site", ROOT / "scripts/check-ota-site.py")
checker = importlib.util.module_from_spec(spec)
spec.loader.exec_module(checker)


def create_files(root, names):
    for name in names:
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("fixture")


class OtaSiteTests(unittest.TestCase):
    def test_payload_requires_the_exact_installer_inventory(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            create_files(root, checker.RELEASE_FILES)
            checker.validate_payload(root)
            extra = root / "installer" / "extra.txt"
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

    def test_archive_validates_all_versions_and_git_modes(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)

            def git(*command):
                return subprocess.check_output(["git", "-C", str(root), *command], text=True).strip()

            def validate():
                git("add", "--all")
                checker.validate_tree(root, git("write-tree"))

            git("init", "--quiet")
            git("config", "core.filemode", "true")
            create_files(root, checker.SITE_FILES)
            for version in ("0.7.57-dev", "0.7.58-dev"):
                create_files(root / "versions" / version, checker.RELEASE_FILES)
            validate()

            extra = root / "extra.txt"
            extra.write_text("unexpected")
            with self.assertRaisesRegex(ValueError, "Unexpected path"):
                validate()
            extra.unlink()

            historical = root / "versions" / "0.7.57-dev"
            bundle = historical / "ota.zip"
            bundle.chmod(0o755)
            with self.assertRaisesRegex(ValueError, "Unexpected file mode"):
                validate()
            bundle.unlink()
            bundle.symlink_to(historical / "source.tar.gz")
            with self.assertRaisesRegex(ValueError, "Unexpected file mode"):
                validate()
            bundle.unlink()
            with self.assertRaisesRegex(ValueError, "Incomplete"):
                validate()


if __name__ == "__main__":
    unittest.main()
