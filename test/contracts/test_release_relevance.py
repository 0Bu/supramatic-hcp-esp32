import base64
import importlib.util
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location(
    "check_release_relevance", ROOT / "scripts/check-release-relevance.py"
)
guard = importlib.util.module_from_spec(spec)
spec.loader.exec_module(guard)


class ReleaseRelevanceTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.enterContext(patch.object(guard, "GIT", [*guard.GIT, "-C", str(self.root)]))
        self.git("init", "--quiet", "-b", "main")
        self.git("config", "user.name", "Test")
        self.git("config", "user.email", "test@example.invalid")
        self.git("config", "core.hooksPath", "/dev/null")
        self.git("config", "commit.gpgsign", "false")

    def git(self, *command):
        return guard.git_output(*command)

    def commit(self, files):
        for filename, text in files.items():
            path = self.root / filename
            path.parent.mkdir(parents=True, exist_ok=True)
            if text is None:
                path.unlink()
            else:
                path.write_text(text, encoding="utf-8")
        self.git("add", "--all")
        self.git("commit", "--quiet", "-m", "fixture")
        return self.git("rev-parse", "HEAD")

    def baseline(self):
        return {
            "version": "0.7.59",
            "git_commit": self.commit({"version.txt": "0.7.59", "main/app.cpp": "original"}),
        }

    def test_missing_archive_cannot_reset_the_running_publication(self):
        head = self.commit({"version.txt": "0.7.61", "main/app.cpp": "initial"})
        with self.assertRaisesRegex(ValueError, "Stable archive is missing"):
            guard.release_needed(head, None)

    def test_docs_tooling_external_installer_and_version_only_skip(self):
        baseline = self.baseline()
        head = self.commit({
            "version.txt": "0.7.60",
            "README.md": "docs",
            "docs/BUILD.md": "docs",
            "main/README.md": "component docs",
            "security/README.md": "security docs",
            "integrations/esp_hap/ESPRESSIF-LICENSE.txt": "license",
            "installer/web-installer.mjs": "installer",
            ".github/workflows/build.yml": "CI",
            ".github/renovate.json": "automation",
            "test/host/test.cpp": "host test",
            "scripts/ci-build-all.sh": "CI",
        })
        self.assertFalse(guard.release_needed(head, baseline))

    def test_qualified_changes_are_measured_against_the_last_archive(self):
        baseline = self.baseline()
        paths = (
            "main/app.cpp",
            "main/ulp/engine.cpp",
            "main/www/ui.html",
            "main/logic/helper.hpp",
            "main/idf_component.yml",
            "main/ulp/CMakeLists.txt",
            "profiles/ulp/sdkconfig.defaults",
            "partitions.csv",
            "esp-matter-toolchain.txt",
            "security/ota-public-key.txt",
            "dependencies.lock.homekit_matter",
            "integrations/esp_hap/overlays.py",
            "patches/esp-homekit-sdk/fix.patch",
            "scripts/product-ulp-contract.py",
        )
        for name in paths:
            with self.subTest(name=name):
                self.git("reset", "--hard", baseline["git_commit"])
                self.commit({name: "changed", "version.txt": "0.7.60"})
                head = self.commit({"docs/BUILD.md": "newer docs"})
                self.assertTrue(guard.release_needed(head, baseline))

    def test_reverted_changes_skip_and_deletions_qualify(self):
        baseline = self.baseline()
        self.commit({"main/app.cpp": "changed", "version.txt": "0.7.60"})
        head = self.commit({"main/app.cpp": "original"})
        self.assertFalse(guard.release_needed(head, baseline))
        head = self.commit({"main/app.cpp": None})
        self.assertTrue(guard.release_needed(head, baseline))

    def test_divergent_history_stale_checkout_and_wrong_version_fail(self):
        baseline = self.baseline()
        head = self.commit({"main/app.cpp": "changed"})
        with self.assertRaisesRegex(ValueError, "without advancing"):
            guard.release_needed(head, baseline)
        with self.assertRaisesRegex(ValueError, "exact main checkout"):
            guard.release_needed(baseline["git_commit"], baseline)
        with self.assertRaisesRegex(ValueError, "recorded version"):
            guard.release_needed(head, {**baseline, "version": "0.7.57-dev"})

        self.git("reset", "--hard", baseline["git_commit"])
        other = self.commit({"main/other.cpp": "other"})
        with self.assertRaisesRegex(ValueError, "not an ancestor"):
            guard.release_needed(other, {"git_commit": head, "version": "0.7.59"})

    def test_follow_up_must_be_stable_valid_and_newer_for_the_device(self):
        baseline = self.baseline()
        self.commit({"main/app.cpp": "changed", "version.txt": "0.7.60"})
        for version, error in (
            ("0.7.59", "without advancing"),
            ("0.7.60-dev", "requires a stable firmware version"),
            ("0.7.65536", "OTA schema limits"),
            ("0.7.00059", "Invalid firmware version"),
        ):
            with self.subTest(version=version):
                head = self.commit({"version.txt": version})
                with self.assertRaisesRegex(ValueError, error):
                    guard.release_needed(head, baseline)

    def test_shallow_checkout_fetches_main_history_without_pages_payloads(self):
        baseline = self.baseline()
        head = self.commit({"main/app.cpp": "changed", "version.txt": "0.7.60"})
        pages = self.git("commit-tree", f"{head}^{{tree}}", "-m", "unrelated Pages archive")
        self.git("branch", "gh-pages", pages)
        self.git("tag", "archive-only", pages)
        shallow = self.enterContext(tempfile.TemporaryDirectory())
        self.git("clone", "--quiet", "--depth=1", "--branch=main", "--no-tags",
                 self.root.as_uri(), shallow)
        with patch.object(guard, "GIT", ["git", "--no-replace-objects", "-C", shallow]):
            self.git("config", f"url.{self.root.as_uri()}.insteadOf",
                     "https://github.com/owner/project.git")
            self.assertEqual(self.git("rev-parse", "--is-shallow-repository"), "true")
            guard.fetch_main_history("owner/project")
            self.assertEqual(self.git("rev-parse", "HEAD"), head)
            self.assertEqual(guard.source_version(baseline["git_commit"]), baseline["version"])
            self.assertTrue(guard.release_needed(head, baseline))
            observed_pages = subprocess.run([*guard.GIT, "cat-file", "-e", pages],
                                            capture_output=True)
            self.assertNotEqual(observed_pages.returncode, 0)


class PagesBaselineTests(unittest.TestCase):
    def test_only_a_successful_archive_ref_lookup_can_prove_absence(self):
        with patch.object(guard.subprocess, "run") as run:
            run.return_value = subprocess.CompletedProcess([], 2, stdout="")
            self.assertIsNone(guard.archive_head("owner/project"))
            command = run.call_args.args[0]
            self.assertIn("credential.helper=!gh auth git-credential", command)
            self.assertEqual(command[-1], "refs/heads/gh-pages")
            self.assertEqual(run.call_args.kwargs["env"]["GIT_TERMINAL_PROMPT"], "0")
            for code, output in ((128, ""), (0, ""), (2, "unexpected")):
                with self.subTest(code=code, output=output):
                    run.return_value = subprocess.CompletedProcess([], code, stdout=output)
                    with self.assertRaisesRegex(ValueError, "authenticated Pages archive"):
                        guard.archive_head("owner/project")

    def test_latest_blob_must_match_the_highest_retained_release_at_the_exact_tip(self):
        archive, tree, blob = "1" * 40, "2" * 40, "3" * 40
        metadata = dict(version="0.7.61", git_commit="4" * 40, ota_zip_sha256="5" * 64)
        raw = json.dumps(metadata).encode()
        entry = {"mode": "100644", "type": "blob", "sha": blob}
        latest = {"path": "latest.json", **entry}
        release = {"path": "versions/0.7.61/release.json", **entry}
        listing = {"sha": tree, "truncated": False, "tree": [latest, release]}
        objects = {
            f"commits/{archive}": {"sha": archive, "tree": {"sha": tree}},
            f"trees/{tree}?recursive=1": listing,
            f"blobs/{blob}": {"sha": blob, "encoding": "base64", "size": len(raw),
                              "content": base64.b64encode(raw).decode()},
        }
        with patch.object(guard, "github_json", side_effect=lambda repo, key: objects[key]):
            self.assertEqual(guard.archived_release("owner/project", archive), metadata)
            latest["mode"] = "120000"
            with self.assertRaisesRegex(ValueError, "regular Git blob"):
                guard.archived_release("owner/project", archive)
            latest["mode"] = "100644"
            release["sha"] = "7" * 40
            with self.assertRaisesRegex(ValueError, "differs from the retained release"):
                guard.archived_release("owner/project", archive)
            release["sha"] = blob
            listing["tree"].append({"path": "versions/0.7.58-dev/release.json", **entry})
            self.assertEqual(guard.archived_release("owner/project", archive), metadata)
            listing["tree"].append({"path": "versions/0.7.62/release.json", **entry})
            with self.assertRaisesRegex(ValueError, "latest retained version"):
                guard.archived_release("owner/project", archive)
            listing["tree"].pop()
            legacy_raw = json.dumps({**metadata, "source_tar_gz_sha256": "6" * 64}).encode()
            objects[f"blobs/{blob}"] = {"sha": blob, "encoding": "base64", "size": len(legacy_raw),
                                        "content": base64.b64encode(legacy_raw).decode()}
            self.assertEqual(guard.archived_release("owner/project", archive)["version"], "0.7.61")
            listing["truncated"] = True
            with self.assertRaisesRegex(ValueError, "complete Pages archive tree"):
                guard.archived_release("owner/project", archive)

    def test_archive_metadata_rejects_duplicate_fields(self):
        with self.assertRaisesRegex(ValueError, "Duplicate field"):
            guard.parse_json(b'{"version":"0.7.58-dev","version":"0.7.59"}')


if __name__ == "__main__":
    unittest.main()
