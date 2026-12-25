"""Repository contracts for the Antigravity-only agentic setup, Makefile facade, and local wrappers."""

from __future__ import annotations

import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]


def load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def parse_frontmatter(text: str) -> dict[str, str]:
    match = re.match(r"^---\n(.*?)\n---\n", text, re.DOTALL)
    if not match:
        raise AssertionError("missing YAML frontmatter block")
    fields: dict[str, str] = {}
    current_key = ""
    for line in match.group(1).splitlines():
        if not line.strip():
            continue
        if line.startswith((" ", "\t")) and current_key:
            fields[current_key] = (fields[current_key] + " " + line.strip()).strip()
            continue
        if ":" not in line:
            raise AssertionError(f"invalid frontmatter line: {line!r}")
        key, val = line.split(":", 1)
        current_key = key.strip()
        fields[current_key] = val.strip()
    return fields


class AgentSetupContracts(unittest.TestCase):
    def test_no_codex_claude_or_undiscovered_agent_dirs(self) -> None:
        self.assertFalse((ROOT / ".codex").exists(), ".codex must not exist")
        self.assertFalse((ROOT / ".claude").exists(), ".claude must not exist")
        self.assertFalse(
            (ROOT / ".agents/agents").exists(),
            ".agents/agents is not discovered by Antigravity; keep review checklists under project-review/references/",
        )
        for path in [
            ROOT / "AGENTS.md",
            ROOT / "main/AGENTS.md",
            ROOT / "main/logic/AGENTS.md",
            *sorted((ROOT / ".agents").rglob("*")),
        ]:
            if path.is_file():
                text = path.read_text(encoding="utf-8")
                self.assertNotRegex(text, r"(?i)\b(?:codex|claude)\b", f"unexpected runner reference in {path}")

    def test_agents_md_budget(self) -> None:
        files = [ROOT / "AGENTS.md", ROOT / "main/AGENTS.md", ROOT / "main/logic/AGENTS.md"]
        total = 0
        for path in files:
            self.assertTrue(path.is_file(), f"missing {path}")
            size = len(path.read_bytes())
            self.assertLess(size, 24000, f"{path} exceeds 24,000-byte per-file rule cap")
            total += size
        self.assertLess(total, 32000, "combined AGENTS.md chain exceeds 32,000 bytes")

    def test_hooks_json_and_targets(self) -> None:
        hooks_path = ROOT / ".agents/hooks.json"
        self.assertTrue(hooks_path.is_file())
        data = json.loads(hooks_path.read_text(encoding="utf-8"))
        self.assertEqual(set(data.keys()), {"safety-guards", "pr-gates", "cpp-format"})
        for group_name, events in data.items():
            for event_name, entries in events.items():
                self.assertIn(event_name, {"PreToolUse", "PostToolUse"}, group_name)
                for entry in entries:
                    self.assertTrue(entry.get("matcher"))
                    for handler in entry["hooks"]:
                        cmd = handler["command"]
                        self.assertIn("tools/agent-hooks/agent_hook.py", cmd)
                        script_rel = cmd.split()[1]
                        target = (hooks_path.parent / script_rel).resolve()
                        self.assertTrue(target.is_file(), f"missing hook target: {target}")

    def test_skills_inventory_references_and_contracts(self) -> None:
        expected = {"project-review", "ota", "device-triage", "usb-flash"}
        actual = {p.name for p in (ROOT / ".agents/skills").iterdir() if p.is_dir()}
        self.assertEqual(actual, expected)
        for name in expected:
            skill_file = ROOT / ".agents/skills" / name / "SKILL.md"
            self.assertTrue(skill_file.is_file(), f"missing {skill_file}")
            fm = parse_frontmatter(skill_file.read_text(encoding="utf-8"))
            self.assertEqual(set(fm.keys()), {"name", "description"}, f"unexpected frontmatter keys in {skill_file}")
            self.assertEqual(fm["name"].strip('"\''), name)
            self.assertTrue(fm["description"])

        refs_dir = ROOT / ".agents/skills/project-review/references"
        expected_refs = {"hcp-motion-safety.md", "heap-safety.md", "doc-drift.md", "build-contract.md"}
        self.assertEqual({p.name for p in refs_dir.glob("*.md")}, expected_refs)

        ota_text = (ROOT / ".agents/skills/ota/SKILL.md").read_text(encoding="utf-8")
        usb_text = (ROOT / ".agents/skills/usb-flash/SKILL.md").read_text(encoding="utf-8")
        review_text = (ROOT / ".agents/skills/project-review/SKILL.md").read_text(encoding="utf-8")
        triage_text = (ROOT / ".agents/skills/device-triage/SKILL.md").read_text(encoding="utf-8")

        for text in (ota_text, usb_text):
            self.assertIn("scripts/matter-docker.sh python3 scripts/verify-ota-artifact.py", text)
            self.assertNotIn("scripts/idf-docker.sh python3 scripts/verify-ota-artifact.py", text)
            self.assertIn("$OTA_SIGNING_KEY_FILE", text)

        self.assertIn("git diff --stat", review_text)
        self.assertIn("$hcp-motion-audit", review_text)
        self.assertIn("$heap-safety-review", review_text)

        mcp_hdr = (ROOT / "main/logic/mcp.hpp").read_text(encoding="utf-8")
        real_tools = set(re.findall(r'\{ToolKind::\w+,\s*"([a-z0-9_]+)"', mcp_hdr))
        self.assertTrue(real_tools, "failed to parse MCP tools from main/logic/mcp.hpp")
        for tool in real_tools:
            self.assertIn(tool, triage_text, f"device-triage skill missing real MCP tool {tool}")


class MakefileAndWrapperContracts(unittest.TestCase):
    def setUp(self) -> None:
        self.text = (ROOT / "Makefile").read_text(encoding="utf-8")
        self.non_comment_lines = [line for line in self.text.splitlines() if not line.lstrip().startswith("#")]

    def test_gnu_make_381_compatibility(self) -> None:
        # macOS ships GNU Make 3.81; .SHELLFLAGS (3.82+) and != (4.0+) break silently or fail.
        for line in self.non_comment_lines:
            self.assertNotIn(".SHELLFLAGS", line)
            self.assertNotRegex(line, r"^[A-Za-z0-9_]+\s*!=")
        self.assertIn(".NOTPARALLEL:", self.non_comment_lines, "Makefile must serialize Docker/test targets")

    def test_security_sensitive_commands_stay_outside_makefile(self) -> None:
        body = "\n".join(self.non_comment_lines)
        for forbidden in (
            "sign-ota.sh",
            "deploy-ota.py",
            "ulp-migration.py",
            "serve-installer.py",
            "record-bench.py",
            "espsecure",
            "esptool",
            "git push",
            "gh pr",
        ):
            self.assertNotIn(forbidden, body, f"Makefile must not wrap {forbidden}")

    def test_expected_targets_parse_and_dry_run(self) -> None:
        targets = (
            "help",
            "check",
            "check-host",
            "check-firmware",
            "check-full",
            "fetch",
            "fetch-check",
            "format-check",
            "format",
            "test-contracts",
            "test-hooks",
            "test-mock",
            "test-runtime",
            "test-ui",
            "test-browser",
            "test",
            "test-sanitizers",
            "test-sanitizers-host",
            "build",
            "build-uart",
            "build-dev",
            "build-ulp-bridge",
            "build-all",
            "hooks",
            "clean",
        )
        for target in targets:
            with self.subTest(target=target):
                res = subprocess.run(["make", "-C", str(ROOT), "-n", target], check=False, capture_output=True, text=True)
                self.assertEqual(res.returncode, 0, res.stderr)

        filtered = subprocess.run(
            ["make", "-C", str(ROOT), "-n", "test-runtime", "SUITE=ota syslog"],
            check=True,
            capture_output=True,
            text=True,
        )
        self.assertIn("--suite ota --suite syslog", filtered.stdout)

    def test_format_and_runtime_wrapper_cli_guards(self) -> None:
        fmt = str(ROOT / "scripts/run-format-check.sh")
        extra = subprocess.run(["bash", fmt, "--fix", "--bogus"], check=False, capture_output=True, text=True)
        self.assertEqual(extra.returncode, 2)
        env = dict(os.environ, CLANG_FORMAT="nonexistent-clang-format-18")
        missing = subprocess.run(["bash", fmt], env=env, check=False, capture_output=True, text=True)
        self.assertEqual(missing.returncode, 1)
        self.assertIn("clang-format18 is required", missing.stderr)
        self.assertNotIn("command not found", missing.stderr)

        rt = str(ROOT / "scripts/run-runtime-integration-tests.sh")
        san = str(ROOT / "scripts/run-sanitizer-tests.sh")
        rt_list = subprocess.run(["bash", rt, "--list"], check=False, capture_output=True, text=True)
        self.assertEqual(rt_list.returncode, 0, rt_list.stderr)
        self.assertIn("ota", rt_list.stdout.splitlines())
        self.assertIn("home-ui", rt_list.stdout.splitlines())

        san_list = subprocess.run(["bash", san, "--list"], check=False, capture_output=True, text=True)
        self.assertEqual(san_list.returncode, 0, san_list.stderr)
        self.assertIn("ota", san_list.stdout.splitlines())
        self.assertNotIn("home-ui", san_list.stdout.splitlines())

        self.assertEqual(subprocess.run(["bash", rt, "--suite", "nonexistent"], check=False, capture_output=True).returncode, 2)
        self.assertEqual(subprocess.run(["bash", san, "--suite", "home-ui"], check=False, capture_output=True).returncode, 2)

    def test_fetch_components_local_seed_enforces_hash_and_rejects_symlinks(self) -> None:
        fetcher = load_module("fetch_components_seed", ROOT / "scripts/fetch-components.py")
        payload = b"deterministic-test-archive-bytes"
        component = {"name": "demo", "sha256": hashlib.sha256(payload).hexdigest()}
        with tempfile.TemporaryDirectory(prefix="supramatic-seed-") as tmp:
            base = Path(tmp)
            seed_dir = base / "seed"
            seed_dir.mkdir()
            dest = base / "out.download"
            old_env = os.environ.get("SUPRAMATIC_UPSTREAM_CACHE")
            try:
                os.environ["SUPRAMATIC_UPSTREAM_CACHE"] = str(seed_dir)
                (seed_dir / "demo.tar.gz").write_bytes(b"corrupted")
                self.assertFalse(fetcher.try_seed_from_local(component, dest))
                self.assertFalse(dest.exists())

                real_file = base / "real.tar.gz"
                real_file.write_bytes(payload)
                (seed_dir / "demo.tar.gz").unlink()
                (seed_dir / "demo.tar.gz").symlink_to(real_file)
                self.assertFalse(fetcher.try_seed_from_local(component, dest))
                self.assertFalse(dest.exists())

                (seed_dir / "demo.tar.gz").unlink()
                (seed_dir / "demo.tar.gz").write_bytes(payload)
                self.assertTrue(fetcher.try_seed_from_local(component, dest))
                self.assertEqual(dest.read_bytes(), payload)
            finally:
                if old_env is None:
                    os.environ.pop("SUPRAMATIC_UPSTREAM_CACHE", None)
                else:
                    os.environ["SUPRAMATIC_UPSTREAM_CACHE"] = old_env


if __name__ == "__main__":
    unittest.main()
