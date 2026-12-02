"""Repository contracts for the Antigravity-only agentic setup."""

from __future__ import annotations

import json
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]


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
    def test_no_codex_or_claude_artifacts(self) -> None:
        self.assertFalse((ROOT / ".codex").exists(), ".codex must not exist")
        self.assertFalse((ROOT / ".claude").exists(), ".claude must not exist")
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

    def test_read_only_reviewers(self) -> None:
        expected = {
            "hcp_motion_safety_reviewer",
            "heap_safety_reviewer",
            "doc_drift_checker",
            "build_contract_reviewer",
        }
        actual = {p.stem for p in (ROOT / ".agents/agents").glob("*.md")}
        self.assertEqual(actual, expected)
        for name in expected:
            fm = parse_frontmatter((ROOT / ".agents/agents" / f"{name}.md").read_text(encoding="utf-8"))
            self.assertEqual(fm.get("name", "").strip('"\''), name)
            self.assertTrue(fm.get("description"))
            self.assertEqual(fm.get("mainAgent"), "false")
            self.assertEqual(fm.get("subagent"), "true")
            self.assertEqual(fm.get("commandExecutionPolicy", "").strip('"\''), "off")
            self.assertEqual(fm.get("inheritMcp"), "false")
            self.assertEqual(fm.get("tools", ""), "[read_file]")

    def test_skills_inventory_and_frontmatter(self) -> None:
        expected = {
            "project-review",
            "pr-hygiene",
            "skill-audit",
            "hcp-motion-audit",
            "ota",
            "device-triage",
            "usb-flash",
        }
        actual = {p.name for p in (ROOT / ".agents/skills").iterdir() if p.is_dir()}
        self.assertEqual(actual, expected)
        for name in expected:
            skill_file = ROOT / ".agents/skills" / name / "SKILL.md"
            self.assertTrue(skill_file.is_file(), f"missing {skill_file}")
            fm = parse_frontmatter(skill_file.read_text(encoding="utf-8"))
            self.assertEqual(set(fm.keys()), {"name", "description"}, f"unexpected frontmatter keys in {skill_file}")
            self.assertEqual(fm["name"].strip('"\''), name)
            self.assertTrue(fm["description"])

        ota_text = (ROOT / ".agents/skills/ota/SKILL.md").read_text(encoding="utf-8")
        usb_text = (ROOT / ".agents/skills/usb-flash/SKILL.md").read_text(encoding="utf-8")
        review_text = (ROOT / ".agents/skills/project-review/SKILL.md").read_text(encoding="utf-8")
        self.assertIn("scripts/matter-docker.sh python3 scripts/verify-ota-artifact.py", ota_text)
        self.assertNotIn("scripts/idf-docker.sh python3 scripts/verify-ota-artifact.py", ota_text)
        self.assertIn("scripts/matter-docker.sh python3 scripts/verify-ota-artifact.py", usb_text)
        self.assertNotIn("scripts/idf-docker.sh python3 scripts/verify-ota-artifact.py", usb_text)
        self.assertIn("git diff --stat", review_text)


if __name__ == "__main__":
    unittest.main()
