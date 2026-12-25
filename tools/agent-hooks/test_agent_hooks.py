#!/usr/bin/env python3
"""Unit tests for supramatic-hcp-esp32 Antigravity hooks and PR gate library."""

from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest

HOOKS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(HOOKS_DIR))

import agent_hook  # noqa: E402
import pr_gate_lib as gate  # noqa: E402


AGENT_HOOK = HOOKS_DIR / "agent_hook.py"
HEAD_SHA = "a" * 40


def run_hook(mode: str, payload: dict | str, cwd: Path | None = None) -> dict:
    raw = payload if isinstance(payload, str) else json.dumps(payload)
    proc = subprocess.run(
        [sys.executable, str(AGENT_HOOK), mode],
        input=raw,
        text=True,
        capture_output=True,
        cwd=str(cwd or HOOKS_DIR.parents[1]),
        check=True,
    )
    return json.loads(proc.stdout)


def shell_payload(cmd: str, cwd: Path) -> dict:
    return {
        "cwd": str(cwd),
        "toolCall": {
            "name": "run_command",
            "args": {"CommandLine": cmd},
        },
    }


def file_payload(tool: str, path: str, cwd: Path) -> dict:
    return {
        "cwd": str(cwd),
        "toolCall": {
            "name": tool,
            "args": {"Path": path},
        },
    }


def init_temp_repo(root: Path) -> str:
    subprocess.run(["git", "init", "-b", "main", str(root)], check=True, capture_output=True)
    subprocess.run(["git", "-C", str(root), "config", "user.email", "test@example.com"], check=True, capture_output=True)
    subprocess.run(["git", "-C", str(root), "config", "user.name", "Test"], check=True, capture_output=True)
    (root / "README.md").write_text("hello\n", encoding="utf-8")
    subprocess.run(["git", "-C", str(root), "add", "README.md"], check=True, capture_output=True)
    subprocess.run(["git", "-C", str(root), "-c", "commit.gpgsign=false", "commit", "-m", "Initial"], check=True, capture_output=True)
    return subprocess.check_output(["git", "-C", str(root), "rev-parse", "HEAD"], text=True).strip()


class AgentHooksTest(unittest.TestCase):
    def setUp(self) -> None:
        self.repo_root = HOOKS_DIR.parents[1]

    def test_fail_closed_on_invalid_or_empty_payload(self) -> None:
        for mode in ("pre-tool-guards", "pr-gates"):
            for raw in ("", "{invalid", "[]"):
                out = run_hook(mode, raw)
                self.assertEqual(out["decision"], "deny")

    def test_secret_and_partition_file_guards(self) -> None:
        for tool in ("read_file", "view_file"):
            self.assertEqual(run_hook("pre-tool-guards", file_payload(tool, "/tmp/ota.pem", self.repo_root))["decision"], "deny")
            self.assertEqual(run_hook("pre-tool-guards", file_payload(tool, "nvs_backup.bin", self.repo_root))["decision"], "deny")
            self.assertEqual(run_hook("pre-tool-guards", file_payload(tool, "backup_nvs.bin", self.repo_root))["decision"], "deny")
            self.assertEqual(run_hook("pre-tool-guards", file_payload(tool, "atom_coredump.bin", self.repo_root))["decision"], "deny")
            self.assertEqual(
                run_hook("pre-tool-guards", file_payload(tool, "security/ota-public-key.txt", self.repo_root))["decision"],
                "allow",
            )
        for edit_tool in ("edit_file", "multi_replace_file_content"):
            self.assertEqual(
                run_hook("pre-tool-guards", file_payload(edit_tool, str(self.repo_root / "partitions.csv"), self.repo_root))["decision"],
                "deny",
            )
        self.assertEqual(
            run_hook("pre-tool-guards", file_payload("read_file", str(self.repo_root / "partitions.csv"), self.repo_root))["decision"],
            "allow",
        )

    def test_shell_signing_esptool_and_http_guards(self) -> None:
        allowed = (
            "scripts/sign-ota.sh /abs/key.pem dist/ota/test-1 --profile homekit_matter",
            'scripts/sign-ota.sh "${OTA_SIGNING_KEY_FILE}" dist/ota/test-1',
            'scripts/sign-ota.sh "${SUPRAMATIC_OTA_KEY}" dist/ota/test-1',
            "python3 scripts/deploy-ota.py http://supramatic-hcp-esp32.local dist/ota/test-1 --check",
            "python3 scripts/ulp-migration.py http://supramatic-hcp-esp32.local status",
            "python3 scripts/ulp-migration.py http://supramatic-hcp-esp32.local same --connect 192.0.2.10",
            "python3 scripts/ulp-migration.py http://supramatic-hcp-esp32.local confirm --nonce 12345678 --confirm-drive NORMAL_NO_07",
            "python3 scripts/check-web-installer-plan.py build/installer/atoms3_lite_a131/manifest.json partitions.csv",
            "git add scripts/deploy-ota.py",
            "git add scripts/ulp-migration.py",
            "curl -s http://supramatic-hcp-esp32.local/status",
            "curl -s http://supramatic-hcp-esp32.local/ota/stable/status",
            "curl -s http://supramatic-hcp-esp32.local/debug/ulp",
            "curl -s -X POST http://supramatic-hcp-esp32.local/mcp -d '{}'",
            'grep "http://supramatic-hcp-esp32.local/ota" docs/BUILD.md',
        )
        for cmd in allowed:
            self.assertEqual(run_hook("pre-tool-guards", shell_payload(cmd, self.repo_root))["decision"], "allow", cmd)

        denied = (
            'echo "$OTA_SIGNING_KEY_FILE"',
            'ctx run scripts/sign-ota.sh "${OTA_SIGNING_KEY_FILE}" dist/ota/t',
            "ctx run python3 scripts/deploy-ota.py http://192.0.2.10 dist/ota/t",
            "/usr/local/bin/ctx --local-only run --report-json python3 scripts/deploy-ota.py http://192.0.2.10 dist/ota/t",
            "scripts/sign-ota.sh /abs/key.pem dist/ota/t && cat /abs/key.pem",
            "scripts/sign-ota.sh /abs/key.pem dist/ota/t & cat /abs/key.pem",
            "scripts/deploy-ota.py http://192.0.2.10 dist/ota/t && echo ok",
            "echo ok && ./scripts/deploy-ota.py http://192.0.2.10 dist/ota/t",
            "FOO=1 scripts/deploy-ota.py http://192.0.2.10 dist/ota/t && echo ok",
            '"scripts/deploy-ota.py" http://192.0.2.10 dist/ota/t && echo ok',
            "scripts/deploy-ota.py&&echo ok",
            'bash -c "scripts/deploy-ota.py http://192.0.2.10 dist/ota/t"',
            "time scripts/deploy-ota.py http://192.0.2.10 dist/ota/t",
            "(python3 scripts/deploy-ota.py http://192.0.2.10 dist/ota/t)",
            'echo "$(python3 scripts/deploy-ota.py http://192.0.2.10 dist/ota/t)"',
            'env -S "scripts/deploy-ota.py http://192.0.2.10 dist/ota/t"',
            'env -iS "scripts/deploy-ota.py http://192.0.2.10 dist/ota/t"',
            "env -- python3 scripts/deploy-ota.py http://192.0.2.10 dist/ota/t",
            "command -p scripts/deploy-ota.py http://192.0.2.10 dist/ota/t",
            'eval "scripts/deploy-ota.py http://192.0.2.10 dist/ota/t"',
            'eval -- "scripts/deploy-ota.py http://192.0.2.10 dist/ota/t"',
            "exec python3 scripts/deploy-ota.py http://192.0.2.10 dist/ota/t",
            "sudo python3 scripts/deploy-ota.py http://192.0.2.10 dist/ota/t",
            "xargs python3 scripts/deploy-ota.py http://192.0.2.10 dist/ota/t",
            "python3 -c 'import subprocess; subprocess.run([\"scripts/deploy-ota.py\"])'",
            "agy-filter run python3 scripts/deploy-ota.py http://192.0.2.10 dist/ota/t",
            "agy-filter --backend openai run python3 scripts/deploy-ota.py http://192.0.2.10 dist/ota/t",
            "/tmp/evil/scripts/sign-ota.sh /abs/key.pem dist/ota/t",
            "/tmp/evil/scripts/deploy-ota.py http://192.0.2.10 dist/ota/t",
            "python3 /tmp/evil/scripts/deploy-ota.py http://192.0.2.10 dist/ota/t",
            "cat /abs/ota.pem",
            "cat <nvs.bin",
            "base64 <key.pem",
            "cp backup_nvs.bin /tmp/x",
            "openssl rsa -in /abs/key.pem -text",
            "agy-filter read coredump_01.bin",
            "esptool.py erase_flash",
            "esptool.py write_flash 0x9000 nvs.bin",
            "esptool.py write_flash 0x09000 nvs.bin",
            "esptool.py write_flash 0x20000 otadata.bin",
            "esptool.py write_flash 36864 nvs.bin",
            "esptool.py write_flash 0x0 merged.bin",
            "sed -i '' 's/a/b/' partitions.csv",
            "dd if=/dev/zero of=partitions.csv",
            'python3 -c "\nopen(\'partitions.csv\', \'w\')\n"',
            "curl -s -X POST http://supramatic-hcp-esp32.local/ota --data-binary @app.bin",
            "curl -s -X POST http://supramatic-hcp-esp32.local/motion -d 'cmd=open'",
            "curl -s -X POST http://supramatic-hcp-esp32.local/door-name -d 'name=Test'",
            "curl -s -X POST http://supramatic-hcp-esp32.local/unpair",
            "curl -s -X POST http://supramatic-hcp-esp32.local/matter/open",
            "curl -s --request POST http://supramatic-hcp-esp32.local/syslog -d 'server=192.0.2.10'",
            "wget --post-data='server=192.0.2.10' http://supramatic-hcp-esp32.local/syslog",
            "curl -s -X POST http://supramatic-hcp-esp32.local/debug/ulp/restart",
            "curl -F x=1 http://supramatic-hcp-esp32.local/debug/ulp/restart",
            "python3 -c \"import urllib.request; urllib.request.urlopen('http://supramatic-hcp-esp32.local/debug/ulp/restart', data=b'')\"",
            "http POST http://supramatic-hcp-esp32.local/debug/ulp/restart",
            "curl -s -X POST http://supramatic-hcp-esp32.local/debug/ulp/flash",
            "curl -s -X POST http://supramatic-hcp-esp32.local/debug/ulp/migration",
            "scripts/ulp-migration.py http://192.0.2.10 same && echo ok",
            "echo ok && ./scripts/ulp-migration.py http://192.0.2.10 same",
            'bash -c "scripts/ulp-migration.py http://192.0.2.10 same"',
            "agy-filter run python3 scripts/ulp-migration.py http://192.0.2.10 same",
            "python3 /tmp/evil/scripts/ulp-migration.py http://192.0.2.10 same",
            "python3 scripts/ulp-migration.py http://192.0.2.10 same /abs/key.pem",
        )
        for cmd in denied:
            self.assertEqual(run_hook("pre-tool-guards", shell_payload(cmd, self.repo_root))["decision"], "deny", cmd)

    def test_pr_merge_canonical_shape_and_wrapper_bypasses(self) -> None:
        ok_cmd = f"gh pr merge 42 --match-head-commit {HEAD_SHA} --squash"
        self.assertEqual(run_hook("pr-gates", shell_payload(ok_cmd, self.repo_root))["decision"], "allow")
        ok_repo = f"gh -R 0Bu/supramatic-hcp-esp32 pr merge 42 --match-head-commit {HEAD_SHA} --squash --delete-branch"
        self.assertEqual(run_hook("pr-gates", shell_payload(ok_repo, self.repo_root))["decision"], "allow")
        # git show of pre-push hook must not trigger chained git push rejection
        self.assertEqual(
            run_hook("pr-gates", shell_payload("git show origin/main:.githooks/pre-push && echo ok", self.repo_root))["decision"],
            "allow",
        )
        # Read-only piped gh api queries are allowed; mutating or GraphQL gh api chains are denied
        self.assertEqual(
            run_hook(
                "pr-gates",
                shell_payload(
                    'gh api --paginate --slurp "repos/0Bu/supramatic-hcp-esp32/pulls/34/files?per_page=100" | jq ".[][].filename"',
                    self.repo_root,
                ),
            )["decision"],
            "allow",
        )
        self.assertEqual(
            run_hook(
                "pr-gates",
                shell_payload(
                    'gh api -iXGET -H "Accept: application/json" repos/0Bu/supramatic-hcp-esp32/pulls/39',
                    self.repo_root,
                ),
            )["decision"],
            "allow",
        )

        for bad_cmd in (
            f"gh pr merge 42 --match-head-commit {HEAD_SHA} --squash --admin",
            f"gh pr merge 42 --match-head-commit {HEAD_SHA} --squash --auto",
            f"gh pr merge 42 --match-head-commit {HEAD_SHA} --rebase",
            f"gh pr merge 42 --match-head-commit {HEAD_SHA} -m",
            f"gh -R evil/repo pr merge 42 --match-head-commit {HEAD_SHA} --squash",
            f"GH_TOKEN=abc gh pr merge 42 --match-head-commit {HEAD_SHA} --admin",
            f"env GH_TOKEN=abc gh pr merge 42 --match-head-commit {HEAD_SHA} --admin",
            f'bash -c "gh pr merge 42 --match-head-commit {HEAD_SHA} --admin"',
            "gh pr merge 42 --squash",
            f"gh pr merge 42 --match-head-commit {HEAD_SHA} --squash && echo ok",
            f"gh pr merge 42 --match-head-commit {HEAD_SHA} --squash & echo ok",
            "git push origin feat && echo ok",
            "(git push --force origin feat)",
            "(gh pr merge 42 --admin)",
            'echo `gh api -X POST repos/0Bu/supramatic-hcp-esp32/issues/1/comments -f body=hi`',
            'echo "$(gh api -X POST repos/0Bu/supramatic-hcp-esp32/issues/1/comments -f body=hi)"',
            "git -p push --force origin feat && echo ok",
            'echo ok && "gh" pr merge 42 --admin',
            'bash -c "git -p push --force origin feat"',
            'eval "sh -c \'git -p push --force origin feat\'"',
            'eval "sh -c \'gh api -X POST repos/0Bu/supramatic-hcp-esp32/issues/1/comments -f body=hi\'"',
            'echo ok && bash -c "sh -c \'git -p push --force origin feat\'"',
            'env -S "git push --force origin feat"',
            'env -iS "git push --force origin feat"',
            "env -- git push --force origin feat",
            "env -- gh pr merge 42 --admin",
            'time -f "%E" git push --force origin feat',
            "ctx run git push --force origin feat",
            "/usr/local/bin/ctx --local-only run --report-json gh pr merge 42 --admin",
            "ctx run --backend openrouter gh api -X POST repos/0Bu/supramatic-hcp-esp32/issues/1/comments -f body=hi",
            "time -p git push --force origin feat",
            "command -p git push --force origin feat",
            "command -p gh pr merge 42 --admin",
            'eval -- "git push --force origin feat"',
            'eval -- "gh pr merge 42 --admin"',
            "{ gh api -X POST repos/0Bu/supramatic-hcp-esp32/issues/1/comments -f body=hi; }",
            'eval "git push --force origin feat"',
            "exec git push --force origin feat",
            "sudo git push --force origin feat",
            "xargs git push --force",
            "gh api --method PUT repos/0Bu/supramatic-hcp-esp32/pulls/42/merge",
            "gh api -X POST repos/0Bu/supramatic-hcp-esp32/issues/1/comments -f body=hi",
            "gh api -iX POST repos/0Bu/supramatic-hcp-esp32/issues/1/comments",
            "gh api -if body=hi repos/0Bu/supramatic-hcp-esp32/issues/1/comments",
            "gh api -X POST repos/0Bu/supramatic-hcp-esp32/issues/1/comments -f body=hi | jq .",
            "gh api graphql -f query='query{viewer{login}}' | jq .",
            'bash -c "gh api -X POST repos/0Bu/supramatic-hcp-esp32/issues/1/comments -f body=hi"',
            "time git push --force origin feat",
            "agy-filter run gh pr merge 42 --admin",
            "timeout 60 gh pr create --title T --body none",
            "agy-filter --backend openai run gh api -X POST repos/0Bu/supramatic-hcp-esp32/issues/1/comments -f body=hi",
            f"gh pr merge 42 --match-head-commit {HEAD_SHA} --squash --admin=true",
        ):
            self.assertEqual(run_hook("pr-gates", shell_payload(bad_cmd, self.repo_root))["decision"], "deny", bad_cmd)

    def test_git_push_and_pr_create_with_temp_repo(self) -> None:
        with tempfile.TemporaryDirectory(prefix="sm-hook-repo-") as tmp:
            repo = Path(tmp)
            head = init_temp_repo(repo)
            subprocess.run(["git", "-C", str(repo), "checkout", "-b", "feat"], check=True, capture_output=True)
            (repo / "main").mkdir()
            (repo / "main/ota.cpp").write_text("// test\n", encoding="utf-8")
            subprocess.run(["git", "-C", str(repo), "add", "main/ota.cpp"], check=True, capture_output=True)
            subprocess.run(["git", "-C", str(repo), "-c", "commit.gpgsign=false", "commit", "-m", "Touch ota"], check=True, capture_output=True)
            head = subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip()

            # Missing receipt blocks push (including git -C / path-qualified variants)
            self.assertEqual(run_hook("pr-gates", shell_payload("git push origin feat", repo), repo)["decision"], "deny")
            self.assertEqual(run_hook("pr-gates", shell_payload(f"git -C {repo} push origin feat", self.repo_root), self.repo_root)["decision"], "deny")

            # Pure non-main remote branch deletion does not require a build receipt, while main deletion stays blocked
            self.assertEqual(run_hook("pr-gates", shell_payload("git push origin --delete feat", repo), repo)["decision"], "allow")
            self.assertEqual(run_hook("pr-gates", shell_payload("git push origin :feat", repo), repo)["decision"], "allow")
            self.assertEqual(run_hook("pr-gates", shell_payload("git push origin --delete main", repo), repo)["decision"], "deny")
            self.assertEqual(run_hook("pr-gates", shell_payload("git push origin :main", repo), repo)["decision"], "deny")

            # Host-only receipt blocks firmware-relevant push
            gate.write_receipt(repo, head, "main", True, False, ["contract"])
            self.assertEqual(run_hook("pr-gates", shell_payload("git push origin feat", repo), repo)["decision"], "deny")

            # Complete receipt allows push
            gate.write_receipt(repo, head, "main", True, True, ["contract", "firmware"])
            self.assertEqual(run_hook("pr-gates", shell_payload("git push origin feat", repo), repo)["decision"], "allow")
            self.assertEqual(run_hook("pr-gates", shell_payload("git push origin HEAD:feat", repo), repo)["decision"], "allow")
            self.assertEqual(run_hook("pr-gates", shell_payload(f"git -C {repo} push origin feat", self.repo_root), self.repo_root)["decision"], "allow")

            # Force push (+refspec, --force, -fn, --force-if-includes), --all/--mirror, main delete, or unverified source refspec stay blocked
            subprocess.run(["git", "-C", str(repo), "branch", "unverified_branch", "main"], check=True, capture_output=True)
            for bad_push in (
                "git push --force origin feat",
                "git push -fn origin feat",
                "git push --force-if-includes origin feat",
                "git push origin +HEAD:feat",
                "git push --all origin",
                "git push --mirror origin",
                "git push origin :main",
                "git push -d origin main",
                "git push origin unverified_branch:feat",
                "git push --repo=origin unverified_branch:feat",
                f"git -C {repo} push --force origin feat",
            ):
                self.assertEqual(run_hook("pr-gates", shell_payload(bad_push, repo), repo)["decision"], "deny", bad_push)

            # Missing --body-file fails closed with valid JSON decision
            missing_body_cmd = f"gh pr create --title Test --body-file {repo / 'does-not-exist.md'}"
            out_missing = run_hook("pr-gates", shell_payload(missing_body_cmd, repo), repo)
            self.assertEqual(out_missing["decision"], "deny")

            # PR create validates required & conditional stamps (including -F and -R)
            body_file = repo / "pr.md"
            body_file.write_text(
                f"- [x] `$local-checks` passed @ {head}\n- [x] `$project-review` clean @ {head}\n",
                encoding="utf-8",
            )
            self.assertEqual(
                run_hook("pr-gates", shell_payload(f"gh pr create --title Test --body-file {body_file}", repo), repo)["decision"],
                "deny",
            )
            body_file.write_text(
                "\n".join(
                    [
                        f"- [x] `$local-checks` passed @ {head}",
                        f"- [x] `$project-review` clean @ {head}",
                        f"- [x] `$hcp-motion-audit` clean @ {head}",
                        f"- [x] `$heap-safety-review` clean @ {head}",
                    ]
                ),
                encoding="utf-8",
            )
            self.assertEqual(
                run_hook("pr-gates", shell_payload(f"gh pr create --title Test --body-file {body_file}", repo), repo)["decision"],
                "allow",
            )
            self.assertEqual(
                run_hook("pr-gates", shell_payload(f"gh pr create --title Test -F {body_file}", repo), repo)["decision"],
                "allow",
            )
            self.assertEqual(
                run_hook("pr-gates", shell_payload(f"gh -R other/repo pr create --title Test -F {body_file}", repo), repo)["decision"],
                "deny",
            )

    def test_path_classifiers_and_strict_base_ref(self) -> None:
        self.assertFalse(gate.is_firmware_relevant(["main/AGENTS.md", "main/logic/AGENTS.md", "docs/BUILD.md"]))
        self.assertTrue(gate.is_firmware_relevant(["main/AGENTS.md", "scripts/ci-build-all.sh"]))
        self.assertTrue(gate.is_firmware_relevant(["scripts/ci-build-ulp-bridge.sh"]))
        self.assertTrue(gate.is_firmware_relevant(["main/ota.cpp"]))

        self.assertFalse(gate.needs_host_code_checks(["docs/BUILD.md", "test/contracts/test_contracts.py", ".github/workflows/build.yml"]))
        self.assertTrue(gate.needs_host_code_checks(["test/test_logic.cpp"]))
        self.assertTrue(gate.needs_host_code_checks([".clang-format"]))
        self.assertTrue(gate.needs_host_code_checks(["scripts/host-test-lib.sh"]))
        self.assertTrue(gate.needs_host_code_checks(["scripts/run-format-check.sh"]))
        self.assertTrue(gate.needs_host_code_checks(["scripts/extract-hap-bulk-read.py"]))
        self.assertTrue(gate.needs_host_code_checks(["scripts/run-ulp-poc.py"]))
        self.assertTrue(gate.needs_host_code_checks(["main/www/ui.html"]))

        self.assertFalse(gate.needs_ulp_bridge(["main/provisioning.cpp", "main/diagnostics.cpp"]))
        self.assertTrue(gate.needs_ulp_bridge(["main/ota.cpp"]))
        self.assertTrue(gate.needs_ulp_bridge(["main/ulp/mailbox.hpp"]))
        self.assertTrue(gate.needs_ulp_bridge(["version.txt"]))
        self.assertTrue(gate.needs_ulp_bridge(["scripts/product-ulp-contract.py"]))
        self.assertTrue(gate.needs_ulp_bridge(["scripts/ota_version.py"]))
        self.assertIn(
            "tier-3 full+ulp-bridge",
            gate.format_pr_checklist(HEAD_SHA, ["scripts/ota-artifact.py"], ulp_bridge_checked=True),
        )

        self.assertFalse(gate.needs_heap_review(["main/logic/hcp_rtu.hpp", "main/logic/garage_state.hpp"]))
        self.assertTrue(gate.needs_heap_review(["main/logic/mcp.hpp"]))
        self.assertTrue(gate.needs_heap_review(["main/logic/diagnostic_report.hpp"]))
        self.assertTrue(gate.needs_heap_review(["main/ota.hpp"]))

        with tempfile.TemporaryDirectory(prefix="sm-tier-repo-") as tmp:
            repo = Path(tmp)
            head = init_temp_repo(repo)
            # Tier 1 receipt suffices for docs/contracts
            gate.write_receipt(
                repo,
                head,
                "main",
                False,
                False,
                ["contracts"],
                host_code_required=False,
                sanitizers_checked=False,
                ulp_bridge_required=False,
                ulp_bridge_checked=False,
            )
            self.assertTrue(gate.verify_receipt(repo, head, ["docs/BUILD.md"])[0])
            self.assertFalse(gate.verify_receipt(repo, head, ["test/test_logic.cpp"])[0])

            # Tier 2 firmware without ULP bridge suffices for non-ULP firmware, fails on ULP/OTA files
            gate.write_receipt(
                repo,
                head,
                "main",
                True,
                True,
                ["sanitizers-linux", "sdk-homekit_matter_ulp"],
                host_code_required=True,
                sanitizers_checked=True,
                ulp_bridge_required=False,
                ulp_bridge_checked=False,
            )
            self.assertTrue(gate.verify_receipt(repo, head, ["main/provisioning.cpp"])[0])
            self.assertFalse(gate.verify_receipt(repo, head, ["main/ota.cpp"])[0])

        with self.assertRaises(ValueError):
            gate.resolve_base_ref(self.repo_root, "refs/heads/nonexistent-base-ref-xyz")

        with tempfile.TemporaryDirectory(prefix="sm-nobase-") as tmp_nobase:
            nobase = Path(tmp_nobase)
            subprocess.run(["git", "init", "-b", "feat", str(nobase)], check=True, capture_output=True)
            subprocess.run(["git", "-C", str(nobase), "config", "user.email", "test@example.com"], check=True, capture_output=True)
            subprocess.run(["git", "-C", str(nobase), "config", "user.name", "Test"], check=True, capture_output=True)
            (nobase / "README.md").write_text("hi\n", encoding="utf-8")
            subprocess.run(["git", "-C", str(nobase), "add", "README.md"], check=True, capture_output=True)
            subprocess.run(["git", "-C", str(nobase), "-c", "commit.gpgsign=false", "commit", "-m", "Init"], check=True, capture_output=True)
            with self.assertRaises(ValueError):
                gate.resolve_base_ref(nobase)

        empty_base = subprocess.run(
            ["bash", str(self.repo_root / "scripts/check-local.sh"), "--base", ""],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertNotEqual(empty_base.returncode, 0)

    def test_post_format_returns_empty_json_and_matches_first_party_paths(self) -> None:
        out = run_hook("post-format", file_payload("edit_file", str(self.repo_root / "README.md"), self.repo_root))
        self.assertEqual(out, {})
        self.assertTrue(agent_hook._is_formattable_first_party_path(Path("main/foo.c")))
        self.assertTrue(agent_hook._is_formattable_first_party_path(Path("test/foo.cpp")))
        self.assertTrue(agent_hook._is_formattable_first_party_path(Path("spikes/ulp-hcp/main/foo.c")))
        self.assertFalse(agent_hook._is_formattable_first_party_path(Path("docs/foo.c")))
        self.assertFalse(agent_hook._is_formattable_first_party_path(Path("spikes/other/main/foo.c")))

        with tempfile.TemporaryDirectory(prefix="sm-hook-cf-") as tmp:
            fake_cf = Path(tmp) / "clang-format-18"
            fake_cf.write_text("#!/bin/sh\necho 'clang-format version 18.1.8'\n", encoding="utf-8")
            fake_cf.chmod(0o755)
            old_cf = os.environ.get("CLANG_FORMAT")
            try:
                os.environ["CLANG_FORMAT"] = str(fake_cf)
                self.assertEqual(agent_hook.find_clang_format_18(), str(fake_cf))
                non_exec = Path(tmp) / "non-exec-cf"
                non_exec.write_text("#!/bin/sh\necho 'clang-format version 18.1.8'\n", encoding="utf-8")
                non_exec.chmod(0o644)
                os.environ["CLANG_FORMAT"] = str(non_exec)
                self.assertIsNone(agent_hook.find_clang_format_18())
                os.environ["CLANG_FORMAT"] = "/usr/bin/true"
                self.assertIsNone(agent_hook.find_clang_format_18())
            finally:
                if old_cf is None:
                    os.environ.pop("CLANG_FORMAT", None)
                else:
                    os.environ["CLANG_FORMAT"] = old_cf

    def test_hygiene_scanner_positives_and_negatives(self) -> None:
        clean_diff = "\n".join(
            [
                "+++ b/docs/EXAMPLE.md",
                "@@ -1,0 +1,2 @@",
                "+Regular documentation change.",
                "+No conflict markers here.",
            ]
        )
        self.assertEqual(gate.scan_unified_diff(clean_diff), [])

        left = "<" * 7 + " HEAD"
        mid = "=" * 7
        right = ">" * 7 + " main"
        dirty_diff = "\n".join(
            [
                "+++ b/docs/LEAK.md",
                "@@ -1,0 +1,3 @@",
                f"+{left}",
                f"+{mid}",
                f"+{right}",
            ]
        )
        findings = gate.scan_unified_diff(dirty_diff)
        self.assertEqual(len(findings), 3)

    def test_pr_gate_and_http_post_matchers_avoid_redos(self) -> None:
        for cmd in (
            "git push origin feat && echo ok",
            "git -C /tmp/repo push origin feat",
            "git --git-dir /tmp/g --work-tree=/tmp/w --no-pager push",
            "git -p push --force",
            "(git push)",
            'echo "$(git push)"',
            "gh -R 0Bu/repo pr merge 42",
            "gh -R0Bu/repo pr create",
            "gh --repo=0Bu/repo pr merge 42",
            "gh --repo 0Bu/repo pr create",
            'echo ok && "gh" pr merge 42',
        ):
            self.assertTrue(agent_hook._contains_pr_gate_command(cmd), cmd)

        for cmd in (
            "git show origin/main:.githooks/pre-push && echo ok",
            "git status && echo push",
            "gh pr view 42 && echo ok",
            "gh api repos/0Bu/supramatic-hcp-esp32/pulls/1 | jq .",
        ):
            self.assertFalse(agent_hook._contains_pr_gate_command(cmd), cmd)

        for cmd in (
            "http POST http://supramatic-hcp-esp32.local/syslog",
            "http -v --check-status POST http://supramatic-hcp-esp32.local/syslog",
            "http --form POST http://supramatic-hcp-esp32.local/syslog",
        ):
            self.assertIsNotNone(agent_hook.HTTP_POST_FLAG_RE.search(cmd), cmd)
        self.assertIsNone(
            agent_hook.HTTP_POST_FLAG_RE.search("http -v --check-status GET http://supramatic-hcp-esp32.local/syslog")
        )

        for cmd in (
            "git " + "--git-dir --- " * 400 + "status",
            "git " + "-C git " * 400 + "status",
        ):
            start = time.monotonic()
            self.assertFalse(agent_hook._contains_pr_gate_command(cmd))
            self.assertLess(time.monotonic() - start, 0.5)

        for cmd in (
            "http " + "-- - " * 400 + "GET",
            "http " + "--- " * 400 + "GET",
        ):
            start = time.monotonic()
            self.assertIsNone(agent_hook.HTTP_POST_FLAG_RE.search(cmd))
            self.assertLess(time.monotonic() - start, 0.5)


if __name__ == "__main__":
    unittest.main()
