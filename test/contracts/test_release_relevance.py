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

    def test_resume_detects_failed_pages_deploy_or_incomplete_github_release(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            with patch.object(guard, "GIT", [*guard.GIT, "-C", str(root)]):
                guard.git_output("init", "--quiet", "-b", "main")
                guard.git_output("config", "user.name", "Test")
                guard.git_output("config", "user.email", "test@example.invalid")
                guard.git_output("config", "core.hooksPath", "/dev/null")
                guard.git_output("config", "commit.gpgsign", "false")
                (root / "version.txt").write_text("0.7.61", encoding="utf-8")
                (root / "main.cpp").write_text("v1", encoding="utf-8")
                guard.git_output("add", "--all")
                guard.git_output("commit", "--quiet", "-m", "archived")
                head = guard.git_output("rev-parse", "HEAD")

                pages_head, tree = "1" * 40, "2" * 40
                rel_sha, art_sha, sig_sha = "3" * 40, "4" * 40, "5" * 40
                metadata = {"version": "0.7.61", "git_commit": head, "ota_zip_sha256": "a" * 64}
                rel_raw = json.dumps(metadata).encode()
                art_raw = json.dumps(
                    {"version": "0.7.61", "file": "supramatic-hcp-esp32-0.7.61.bin", "sha256": "b" * 64}
                ).encode()
                sig_raw = b"signature-bytes"
                listing = {
                    "sha": tree,
                    "truncated": False,
                    "tree": [
                        {"path": "latest.json", "mode": "100644", "type": "blob", "sha": rel_sha},
                        {"path": "versions/0.7.61/release.json", "mode": "100644", "type": "blob", "sha": rel_sha},
                        {"path": "versions/0.7.61/ota-artifact.json", "mode": "100644", "type": "blob", "sha": art_sha},
                        {"path": "versions/0.7.61/ota-artifact.sig", "mode": "100644", "type": "blob", "sha": sig_sha},
                        {"path": "versions/0.7.61/ota.zip", "mode": "100644", "type": "blob", "sha": "6" * 40, "size": 1024},
                        {"path": "versions/0.7.61/supramatic-hcp-esp32-0.7.61.bin", "mode": "100644", "type": "blob", "sha": "7" * 40, "size": 2048},
                    ],
                }
                git_objects = {
                    f"commits/{pages_head}": {"sha": pages_head, "tree": {"sha": tree}},
                    f"trees/{tree}?recursive=1": listing,
                    f"blobs/{rel_sha}": {"sha": rel_sha, "encoding": "base64", "size": len(rel_raw), "content": base64.b64encode(rel_raw).decode()},
                    f"blobs/{art_sha}": {"sha": art_sha, "encoding": "base64", "size": len(art_raw), "content": base64.b64encode(art_raw).decode()},
                    f"blobs/{sig_sha}": {"sha": sig_sha, "encoding": "base64", "size": len(sig_raw), "content": base64.b64encode(sig_raw).decode()},
                }

                with patch.object(guard, "github_json", side_effect=lambda _r, k: git_objects[k]):
                    # 1. Archive pushed, Pages deployment failed or absent -> resume required.
                    with patch.object(guard, "github_api_json", return_value=[{"id": 10, "sha": "9" * 40}]):
                        self.assertFalse(guard.pages_deployment_complete("owner/project", head))
                        self.assertTrue(guard.resume_needed("owner/project", head, pages_head, metadata))

                    def failed_deploy(_repo, ep):
                        if ep.startswith("deployments?"):
                            return [{"id": 11, "sha": head}]
                        return [{"state": "failure"}]

                    with patch.object(guard, "github_api_json", side_effect=failed_deploy):
                        self.assertFalse(guard.pages_deployment_complete("owner/project", head))
                        self.assertTrue(guard.resume_needed("owner/project", head, pages_head, metadata))

                    # 2. Pages succeeded for head, but GitHub Release is incomplete -> resume required.
                    def ok_deploy(_repo, ep):
                        if ep.startswith("deployments?"):
                            return [{"id": 12, "sha": head}]
                        return [{"state": "success"}]

                    with patch.object(guard, "github_api_json", side_effect=ok_deploy):
                        self.assertTrue(guard.pages_deployment_complete("owner/project", head))
                        with patch.object(guard, "release_complete", return_value=False) as rel_chk:
                            self.assertTrue(guard.resume_needed("owner/project", head, pages_head, metadata))
                            expected = rel_chk.call_args.args[3]
                            self.assertEqual(set(expected), {
                                "ota.zip",
                                "supramatic-hcp-esp32-0.7.61.bin",
                                "ota-artifact.json",
                                "ota-artifact.sig",
                                "release.json",
                            })
                        # 3. Both Pages and GitHub Release complete -> no resume needed.
                        with patch.object(guard, "release_complete", return_value=True):
                            self.assertFalse(guard.resume_needed("owner/project", head, pages_head, metadata))

                    # 4. A maintenance (docs-only) commit after an archived release preserves resume
                    # when publication is incomplete (checking the release against archived `head`),
                    # and skips resume once both Pages and GitHub Release are complete.
                    (root / "README.md").write_text("docs", encoding="utf-8")
                    guard.git_output("add", "--all")
                    guard.git_output("commit", "--quiet", "-m", "docs")
                    newer_head = guard.git_output("rev-parse", "HEAD")

                    with patch.object(guard, "github_api_json", side_effect=ok_deploy):
                        with patch.object(guard, "release_complete", return_value=False) as rel_chk:
                            self.assertTrue(guard.resume_needed("owner/project", newer_head, pages_head, metadata))
                            self.assertEqual(rel_chk.call_args.args[2], head)
                        with patch.object(guard, "release_complete", return_value=True) as rel_chk:
                            self.assertFalse(guard.resume_needed("owner/project", newer_head, pages_head, metadata))
                            self.assertEqual(rel_chk.call_args.args[2], head)

                    def ok_deploy_newer(_repo, ep):
                        if ep.startswith("deployments?"):
                            return [{"id": 13, "sha": newer_head}]
                        return [{"state": "success"}]

                    with patch.object(guard, "github_api_json", side_effect=ok_deploy_newer):
                        with patch.object(guard, "release_complete", return_value=True):
                            self.assertFalse(guard.resume_needed("owner/project", newer_head, pages_head, metadata))

                    with patch.object(guard, "github_api_json", side_effect=failed_deploy):
                        self.assertTrue(guard.resume_needed("owner/project", newer_head, pages_head, metadata))

                    # 4b. A second maintenance commit after a resumed Pages deploy at `newer_head`
                    # must still recognize `newer_head` (between archived `head` and `third_head`)
                    # as complete, while a deployment from an older pre-archive commit must resume.
                    (root / "README.md").write_text("docs 2", encoding="utf-8")
                    guard.git_output("add", "--all")
                    guard.git_output("commit", "--quiet", "-m", "docs 2")
                    third_head = guard.git_output("rev-parse", "HEAD")

                    with patch.object(guard, "github_api_json", side_effect=ok_deploy_newer):
                        with patch.object(guard, "release_complete", return_value=True):
                            self.assertFalse(guard.resume_needed("owner/project", third_head, pages_head, metadata))

                    def ok_deploy_pre_archive(_repo, ep):
                        if ep.startswith("deployments?"):
                            return [{"id": 14, "sha": "0" * 40}]
                        return [{"state": "success"}]

                    with patch.object(guard, "github_api_json", side_effect=ok_deploy_pre_archive):
                        with patch.object(guard, "release_complete", return_value=True):
                            self.assertTrue(guard.resume_needed("owner/project", third_head, pages_head, metadata))

                # 5. A firmware-relevant commit or version bump after the archive never resumes.
                (root / "main").mkdir(parents=True, exist_ok=True)
                (root / "main/app_main.cpp").write_text("int main() { return 1; }\n", encoding="utf-8")
                guard.git_output("add", "--all")
                guard.git_output("commit", "--quiet", "-m", "firmware change")
                fw_head = guard.git_output("rev-parse", "HEAD")
                self.assertFalse(guard.resume_needed("owner/project", fw_head, pages_head, metadata))

                (root / "version.txt").write_text("0.7.62\n", encoding="utf-8")
                guard.git_output("add", "--all")
                guard.git_output("commit", "--quiet", "-m", "bump version")
                bumped_head = guard.git_output("rev-parse", "HEAD")
                self.assertFalse(guard.resume_needed("owner/project", bumped_head, pages_head, metadata))


if __name__ == "__main__":
    unittest.main()
