---
name: skill-audit
description: >-
  Verify AGENTS.md, .agents/ skills, reviewers, hooks, and scripts/check-local.sh
  against repository facts and run the agent-setup contract and hook selftests.
---

# Skill Audit

Read-only verification that the Antigravity agentic setup stays accurate, concise, and free of drift.

## Steps

1. Inspect `AGENTS.md`, `main/AGENTS.md`, `main/logic/AGENTS.md`, `.agents/hooks.json`, `.agents/agents/*.md`, `.agents/skills/*/SKILL.md`, and `docs/AGENT_SETUP.md`.
2. Verify all referenced paths, scripts, HTTP/MCP routes, profile names, and PR-gate rules match the current repository.
3. Verify only native Antigravity customizations exist (no third-party runner adapter directories or configs).
4. Execute both verification suites:
   - `tools/agent-hooks/selftest.sh`
   - `python3 -m unittest discover -s test/contracts -p 'test_agent_setup.py' -v`
5. Report any stale instructions, missing guards, or failing selftests.
