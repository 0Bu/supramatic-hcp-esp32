#!/usr/bin/env python3
"""Antigravity-native safety, PR-gate, and C++ formatting hooks for supramatic-hcp-esp32."""

from __future__ import annotations

import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
from typing import Any

from pr_gate_lib import (
    collect_changed_files,
    resolve_base_ref,
    run_git,
    validate_pr_body,
    verify_receipt,
)


FILE_TOOLS = {
    "read_file",
    "view_file",
    "edit_file",
    "write_file",
    "replace_file_content",
    "multi_replace_file_content",
    "write_to_file",
}
EDIT_TOOLS = {
    "edit_file",
    "write_file",
    "replace_file_content",
    "multi_replace_file_content",
    "write_to_file",
}

SHELL_META_RE = re.compile(r"(?:&&|\|\||[&;|><`\r\n]|\$\(|\$\{)")
SECRET_FILE_RE = re.compile(
    r"(?:^|/)(?:[^/]*\.(?:pem|key|p12)|nvs[^/]*\.bin|coredump[^/]*\.bin|[^/]*(?:ota_signing_key|project-ota-key)[^/]*)$",
    re.IGNORECASE,
)
MUTATING_HTTP_ROUTE_RE = re.compile(
    r"(?:/ota(?!/status\b)(?:[/?#\s'\"&]|$)|/motion(?:[/?#\s'\"]|$)|/door-name(?:[/?#\s'\"]|$)|/unpair(?:[/?#\s'\"]|$)|/matter/(?:unpair|open)(?:[/?#\s'\"]|$)|/pairing-code(?:[/?#\s'\"]|$))",
    re.IGNORECASE,
)
MUTATING_HTTP_CLIENT_RE = re.compile(
    r"(?:^|[\s;&|(/])(?:[^\s'\";&|]+/)?(?:curl|wget|xh|httpie)\b|\b(?:urllib\.request|http\.client)\b|\brequests\.(?:post|put|delete)\b|(?:^|[\s;&|(/])http\s+(?:--?[A-Za-z]|POST|PUT|DELETE|GET|https?://)",
    re.IGNORECASE,
)
ENV_ASSIGN_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*=.*$")
EXECUTOR_PREFIX_RE = re.compile(r"(?:^|[;&|\s])(?:(?:ba|z|da)?sh|python3?(?:\.\d+)?|env)\b")
PR_GATE_CHAIN_RE = re.compile(
    r"\bgit(?:\s+(?:-[Cc]\s+\S+|--(?:git-dir|work-tree|namespace|super-prefix|config-env)(?:=|\s+)\S+|--[a-z-]+))*\s+push\b"
    r"|\bgh(?:\s+(?:-R\s*\S+|--repo(?:=|\s+)\S+))*\s+pr\s+(?:create|merge)\b"
)
DEBUG_ULP_MUTATION_RE = re.compile(r"/debug/ulp/(?:restart|flash|migration)\b", re.IGNORECASE)
HTTP_POST_FLAG_RE = re.compile(
    r"-X\s*(?:POST|PUT|DELETE)|--(?:request|method)(?:=|\s+)(?:POST|PUT|DELETE)|--json|--data|--post-data|--post-file|-d\b|requests\.(?:post|put|delete)|\bhttp\s+(?:--?[A-Za-z0-9_-]+\s+)*(?:POST|PUT|DELETE)\b",
    re.IGNORECASE,
)


def emit_decision(decision: str, reason: str = "") -> int:
    payload: dict[str, Any] = {"decision": decision}
    if reason:
        payload["reason"] = reason
    print(json.dumps(payload))
    return 0


def read_stdin_payload() -> tuple[dict[str, Any] | None, str | None]:
    raw = sys.stdin.read()
    if not raw.strip():
        return None, "hook payload is empty"
    try:
        data = json.loads(raw)
    except ValueError as exc:
        return None, f"invalid hook JSON payload: {exc}"
    if not isinstance(data, dict):
        return None, "hook payload must be a JSON object"
    return data, None


def extract_tool(payload: dict[str, Any]) -> tuple[str, dict[str, Any]]:
    tc = payload.get("toolCall")
    if isinstance(tc, dict):
        name = str(tc.get("name") or "").strip().lower()
        args = tc.get("args")
        return name, args if isinstance(args, dict) else {}
    name = str(payload.get("tool_name") or "").strip().lower()
    args = payload.get("tool_input")
    return name, args if isinstance(args, dict) else {}


def extract_cwd(payload: dict[str, Any], args: dict[str, Any]) -> Path:
    raw = payload.get("cwd") or args.get("Cwd") or args.get("cwd")
    if not raw and isinstance(payload.get("workspacePaths"), list) and payload["workspacePaths"]:
        raw = payload["workspacePaths"][0]
    if not isinstance(raw, str) or not raw.strip():
        raw = os.getcwd()
    return Path(raw).expanduser().resolve(strict=False)


def resolve_repo_root(cwd: Path) -> Path:
    probe = cwd if cwd.is_dir() else cwd.parent
    res = subprocess.run(
        ["git", "-C", str(probe), "rev-parse", "--show-toplevel"],
        capture_output=True,
        text=True,
        check=False,
    )
    if res.returncode == 0 and res.stdout.strip():
        return Path(res.stdout.strip()).resolve()
    return Path(__file__).resolve().parents[2]


def file_path_from_args(args: dict[str, Any]) -> str:
    for key in ("Path", "AbsolutePath", "TargetFile", "file_path", "path"):
        val = args.get(key)
        if isinstance(val, str) and val.strip():
            return val.strip()
    return ""


def command_from_args(args: dict[str, Any]) -> str:
    for key in ("CommandLine", "command", "cmd"):
        val = args.get(key)
        if isinstance(val, str) and val.strip():
            return val.strip()
    return ""


def _tokens_for_single_command(cmd: str) -> list[str] | None:
    if SHELL_META_RE.search(cmd):
        return None
    try:
        return shlex.split(cmd)
    except ValueError:
        return None


def _strip_env_prefix(tokens: list[str]) -> list[str]:
    idx = 0
    while idx < len(tokens):
        tok = tokens[idx]
        if ENV_ASSIGN_RE.match(tok):
            idx += 1
            continue
        if Path(tok).name == "env":
            idx += 1
            while idx < len(tokens):
                arg = tokens[idx]
                if arg in {"-i", "--ignore-environment", "-0", "--null"}:
                    idx += 1
                elif arg in {"-u", "--unset", "-C", "--chdir"} and idx + 1 < len(tokens):
                    idx += 2
                elif arg.startswith(("--unset=", "--chdir=")) or ENV_ASSIGN_RE.match(arg):
                    idx += 1
                else:
                    break
            continue
        break
    return tokens[idx:]


def _matches_repo_script(script_arg: str, cwd: Path, repo_root: Path, rel_script: str) -> bool:
    candidate = Path(script_arg)
    if not candidate.is_absolute():
        candidate = cwd / candidate
    return candidate.resolve(strict=False) == (repo_root / rel_script).resolve(strict=False)


def _executed_script(tokens: list[str], runners: set[str], prefix_match: str | None = None) -> str | None:
    stripped = _strip_env_prefix(tokens)
    if not stripped:
        return None
    first = Path(stripped[0]).name
    if first in runners or (prefix_match and first.startswith(prefix_match)):
        return stripped[1] if len(stripped) > 1 else None
    return stripped[0]


def is_unchained_sign_ota(cmd: str, cwd: Path, repo_root: Path) -> bool:
    tokens = _tokens_for_single_command(cmd)
    if not tokens:
        return False
    target = _executed_script(tokens, {"bash", "sh"})
    return bool(target and _matches_repo_script(target, cwd, repo_root, "scripts/sign-ota.sh"))


def is_unchained_deploy_ota(cmd: str, cwd: Path, repo_root: Path) -> bool:
    tokens = _tokens_for_single_command(cmd)
    if not tokens:
        return False
    target = _executed_script(tokens, set(), prefix_match="python")
    return bool(target and _matches_repo_script(target, cwd, repo_root, "scripts/deploy-ota.py"))


def _split_shell_segments(cmd: str) -> list[str]:
    segments: list[str] = []
    buf: list[str] = []
    quote: str | None = None
    escaped = False
    idx = 0
    while idx < len(cmd):
        ch = cmd[idx]
        if escaped:
            buf.append(ch)
            escaped = False
            idx += 1
            continue
        if ch == "\\" and quote != "'":
            buf.append(ch)
            escaped = True
            idx += 1
            continue
        if quote is not None:
            buf.append(ch)
            if ch == quote:
                quote = None
            idx += 1
            continue
        if ch in {"'", '"'}:
            quote = ch
            buf.append(ch)
            idx += 1
            continue
        if cmd.startswith(("&&", "||"), idx):
            if buf:
                segments.append("".join(buf))
                buf.clear()
            idx += 2
            continue
        if ch in {";", "|", "&", "\n", "\r", "(", ")"}:
            if buf:
                segments.append("".join(buf))
                buf.clear()
            idx += 1
            continue
        buf.append(ch)
        idx += 1
    if buf:
        segments.append("".join(buf))
    return [seg.strip() for seg in segments if seg.strip()]


def _strip_command_wrappers(tokens: list[str]) -> list[str]:
    stripped = _strip_env_prefix(tokens)
    while stripped:
        head = Path(stripped[0]).name
        if head in {"time", "nice", "nohup", "command", "builtin"}:
            idx = 1
            while idx < len(stripped) and stripped[idx].startswith("-"):
                if stripped[idx] in {"-n", "-p", "--adjustment"} and idx + 1 < len(stripped):
                    idx += 2
                else:
                    idx += 1
            stripped = _strip_env_prefix(stripped[idx:])
            continue
        if head == "timeout":
            idx = 1
            while idx < len(stripped) and stripped[idx].startswith("-"):
                if stripped[idx] in {"-s", "--signal", "-k", "--kill-after"} and idx + 1 < len(stripped):
                    idx += 2
                else:
                    idx += 1
            if idx < len(stripped):
                idx += 1  # skip duration
            stripped = _strip_env_prefix(stripped[idx:])
            continue
        if head in {"agy-filter", "ai-filter"}:
            idx = 1
            while idx < len(stripped) and stripped[idx] != "run":
                tok = stripped[idx]
                if tok in {"--backend", "--model", "--timeout", "-q", "--question"} and idx + 1 < len(stripped):
                    idx += 2
                elif tok.startswith("-"):
                    idx += 1
                else:
                    break
            if idx < len(stripped) and stripped[idx] == "run" and idx + 1 < len(stripped):
                stripped = _strip_env_prefix(stripped[idx + 1 :])
                continue
        break
    return stripped


def _segment_invokes_script(segment: str, script_name: str, depth: int = 0) -> bool:
    if depth > 4:
        return True
    try:
        tokens = shlex.split(segment)
    except ValueError:
        escaped = re.escape(script_name)
        return bool(re.search(rf"(?:^|[\s'\"/]){escaped}(?:$|[\s'\";&|])", segment))
    stripped = _strip_command_wrappers(tokens)
    if not stripped:
        return False
    head = Path(stripped[0]).name
    if head == script_name:
        return True
    if head in {"bash", "sh", "zsh", "dash"}:
        idx = 1
        while idx < len(stripped):
            tok = stripped[idx]
            if re.fullmatch(r"-[A-Za-z]*c", tok) and idx + 1 < len(stripped):
                if _is_script_invocation(stripped[idx + 1], script_name, depth + 1):
                    return True
                idx += 2
                continue
            if not tok.startswith("-"):
                if Path(tok).name == script_name:
                    return True
            idx += 1
        return False
    if head.startswith("python"):
        return any(Path(tok).name == script_name for tok in stripped[1:])
    return False


def _is_script_invocation(cmd: str, script_name: str, depth: int = 0) -> bool:
    if depth > 4:
        return True
    tokens = _tokens_for_single_command(cmd)
    if tokens is None:
        return any(_segment_invokes_script(seg, script_name, depth + 1) for seg in _split_shell_segments(cmd))
    return _segment_invokes_script(cmd, script_name, depth)


def guard_file_tool(tool_name: str, args: dict[str, Any], repo_root: Path) -> str | None:
    raw_path = file_path_from_args(args)
    if not raw_path:
        return None
    norm = raw_path.replace("\\", "/")
    if not norm.endswith("security/ota-public-key.txt") and SECRET_FILE_RE.search(norm):
        return f"access to private key or raw NVS/coredump binary blocked: {raw_path}"
    if tool_name in EDIT_TOOLS:
        resolved = Path(raw_path)
        if not resolved.is_absolute():
            resolved = (repo_root / resolved).resolve(strict=False)
        else:
            resolved = resolved.resolve(strict=False)
        if resolved == (repo_root / "partitions.csv").resolve(strict=False):
            return "editing partitions.csv is blocked by default; NVS/OTA offsets require explicit partition migration approval"
    return None


def guard_shell_command(cmd: str, cwd: Path, repo_root: Path) -> str | None:
    if not cmd:
        return None
    if is_unchained_sign_ota(cmd, cwd, repo_root):
        return None
    if _is_script_invocation(cmd, "sign-ota.sh"):
        return "sign-ota.sh must be invoked directly and unchained via the repository scripts/sign-ota.sh path"

    if re.search(r"SUPRAMATIC_OTA_KEY|ota_signing_key|project-ota-key", cmd, re.IGNORECASE):
        return "private OTA signing key access is allowed only via unchained scripts/sign-ota.sh <key-path> ..."
    if re.search(
        r"(?:^|[\s'\"=/])(?:[^/\s'\"]*/)*[^/\s'\"]*\.(?:pem|key|p12)\b|(?:^|[\s'\"=/])(?:nvs|coredump)[^/\s'\"]*\.bin\b",
        cmd,
        re.IGNORECASE,
    ):
        return "shell access to private keys, NVS dumps, or coredumps is blocked outside unchained scripts/sign-ota.sh"

    if re.search(r"\besptool(?:\.py)?\b", cmd) and re.search(r"\berase[_-]flash\b|\berase[_-]region\b", cmd):
        return "esptool erase_flash / erase_region is blocked to protect Wi-Fi, Matter, and HomeKit NVS"
    if re.search(r"\besptool(?:\.py)?\b", cmd) and re.search(r"\bwrite[_-]flash\b", cmd) and re.search(
        r"\b0x0*(?:9000|20000|30000|50000)\b", cmd, re.IGNORECASE
    ):
        return "direct esptool write_flash to NVS/otadata/Matter/factory_data offsets is blocked; use scripts/serve-installer.py"

    if re.search(r"(?:>|>>|\btee\b|\bsed\s+-i\b|\bperl\s+-i\b|\bpython3?\b|\bmv\b|\bcp\b|\brm\b)[^\n]*\bpartitions\.csv\b", cmd):
        return "modifying partitions.csv from shell is blocked without explicit migration approval"

    if is_unchained_deploy_ota(cmd, cwd, repo_root):
        return None
    if _is_script_invocation(cmd, "deploy-ota.py"):
        return "deploy-ota.py must be invoked directly and unchained via the repository scripts/deploy-ota.py path"

    if MUTATING_HTTP_CLIENT_RE.search(cmd) and MUTATING_HTTP_ROUTE_RE.search(cmd):
        return "raw HTTP mutations to /ota, /motion, /door-name, /unpair, /matter/*, or /pairing-code are blocked; use scripts/deploy-ota.py for authorized LAN OTA"
    if MUTATING_HTTP_CLIENT_RE.search(cmd) and re.search(r"/syslog\b", cmd) and HTTP_POST_FLAG_RE.search(cmd):
        return "raw HTTP POST to /syslog is blocked unless explicitly authorized"
    if MUTATING_HTTP_CLIENT_RE.search(cmd) and DEBUG_ULP_MUTATION_RE.search(cmd) and HTTP_POST_FLAG_RE.search(cmd):
        return "raw HTTP mutations to /debug/ulp/{restart,flash,migration} are blocked unless explicitly authorized"
    return None


def _parse_git_invocation(tokens: list[str]) -> tuple[str, list[str], Path | None] | None:
    idx = 1
    repo_override: Path | None = None
    value_flags = {"-C", "-c", "--git-dir", "--work-tree", "--namespace", "--super-prefix", "--config-env"}
    while idx < len(tokens):
        tok = tokens[idx]
        if tok == "--":
            idx += 1
            break
        if tok in value_flags and idx + 1 < len(tokens):
            if tok == "-C":
                repo_override = Path(tokens[idx + 1])
            idx += 2
            continue
        if tok.startswith(("--git-dir=", "--work-tree=", "--namespace=", "--super-prefix=", "--config-env=")):
            idx += 1
            continue
        if tok.startswith("-"):
            idx += 1
            continue
        return tok, tokens[idx + 1 :], repo_override
    return None


def _parse_gh_invocation(tokens: list[str]) -> tuple[list[str], list[str]]:
    idx = 1
    global_repos: list[str] = []
    sub_parts: list[str] = []
    while idx < len(tokens):
        tok = tokens[idx]
        if tok in {"-R", "--repo"} and idx + 1 < len(tokens):
            global_repos.append(tokens[idx + 1])
            idx += 2
            continue
        if tok.startswith("--repo="):
            global_repos.append(tok.split("=", 1)[1])
            idx += 1
            continue
        if tok.startswith("-R") and len(tok) > 2:
            global_repos.append(tok[2:])
            idx += 1
            continue
        if not tok.startswith("-") and len(sub_parts) < 2:
            sub_parts.append(tok)
            if tok == "api":
                break
        idx += 1
    return sub_parts, global_repos


def check_git_push(sub_tokens: list[str], repo_root: Path) -> str | None:
    if "--dry-run" in sub_tokens or "--help" in sub_tokens or "-h" in sub_tokens:
        return None
    if (
        "--force" in sub_tokens
        or any(re.fullmatch(r"-[A-Za-z]*f[A-Za-z]*", t) for t in sub_tokens)
        or "--force-if-includes" in sub_tokens
        or any(t.startswith("--force-with-lease") for t in sub_tokens)
    ):
        return "force-pushing is blocked; keep history linear"
    positionals = [t for t in sub_tokens if not t.startswith("-")]
    for pos in positionals:
        if pos.startswith("+"):
            return "force-pushing (+refspec) is blocked; keep history linear"

    status = run_git(repo_root, "status", "--porcelain", "--untracked-files=no")
    if status.returncode == 0 and status.stdout.strip():
        return "uncommitted tracked changes present; commit or clean before git push"
    head = run_git(repo_root, "rev-parse", "HEAD")
    if head.returncode != 0 or not head.stdout.strip():
        return "cannot resolve git HEAD for push verification"
    head_sha = head.stdout.strip()
    changed = collect_changed_files(repo_root)
    ok, msg = verify_receipt(repo_root, head_sha, changed)
    if not ok:
        return msg
    return None


def _extract_pr_body_from_tokens(tokens: list[str], cwd: Path) -> tuple[str | None, str | None]:
    idx = 0
    while idx < len(tokens):
        tok = tokens[idx]
        if tok == "--body" and idx + 1 < len(tokens):
            return tokens[idx + 1], None
        if tok.startswith("--body="):
            return tok.split("=", 1)[1], None
        if tok == "--body-file" and idx + 1 < len(tokens):
            body_path = Path(tokens[idx + 1])
            if not body_path.is_absolute():
                body_path = (cwd / body_path).resolve(strict=False)
            if not body_path.is_file():
                return None, f"--body-file not found: {body_path}"
            return body_path.read_text(encoding="utf-8"), None
        if tok.startswith("--body-file="):
            body_path = Path(tok.split("=", 1)[1])
            if not body_path.is_absolute():
                body_path = (cwd / body_path).resolve(strict=False)
            if not body_path.is_file():
                return None, f"--body-file not found: {body_path}"
            return body_path.read_text(encoding="utf-8"), None
        idx += 1
    return None, "gh pr create requires --body or --body-file containing SHA-bound local check and review stamps"


def check_gh_pr_create(tokens: list[str], cwd: Path, repo_root: Path) -> str | None:
    if "--help" in tokens or "-h" in tokens:
        return None
    body, err = _extract_pr_body_from_tokens(tokens, cwd)
    if err:
        return err
    head_res = run_git(repo_root, "rev-parse", "HEAD")
    if head_res.returncode != 0:
        return "cannot resolve git HEAD"
    head_sha = head_res.stdout.strip()
    base_ref = resolve_base_ref(repo_root)
    changed = collect_changed_files(repo_root, base_ref)
    ok, msg = verify_receipt(repo_root, head_sha, changed)
    if not ok:
        return msg
    errors = validate_pr_body(body or "", head_sha, changed)
    if errors:
        return "PR body stamps incomplete: " + "; ".join(errors)
    return None


def check_gh_pr_merge(tokens: list[str], global_repos: list[str]) -> str | None:
    if "--help" in tokens or "-h" in tokens:
        return None
    forbidden = {"--admin", "--auto", "--merge", "-m", "--rebase", "--disable-auto"}
    used_forbidden = [t for t in tokens if t in forbidden or t.startswith(("--admin=", "--auto="))]
    if used_forbidden:
        return f"forbidden gh pr merge flag(s): {', '.join(used_forbidden)}; use canonical --match-head-commit <40-hex-sha> --squash"
    if "--squash" not in tokens:
        return "gh pr merge must specify --squash"
    match_sha = ""
    for i, tok in enumerate(tokens):
        if tok == "--match-head-commit" and i + 1 < len(tokens):
            match_sha = tokens[i + 1]
            break
        if tok.startswith("--match-head-commit="):
            match_sha = tok.split("=", 1)[1]
            break
    if not re.fullmatch(r"[0-9a-f]{40}", match_sha):
        return "gh pr merge requires --match-head-commit <40-hex-sha>"
    for repo_arg in global_repos:
        if repo_arg not in {"0Bu/supramatic-hcp-esp32", "github.com/0Bu/supramatic-hcp-esp32"}:
            return f"unexpected --repo target {repo_arg}"
    return None


def _is_readonly_gh_api(tokens: list[str]) -> bool:
    idx = 0
    while idx < len(tokens):
        tok = tokens[idx]
        if tok in {"-X", "--method"}:
            if idx + 1 >= len(tokens) or tokens[idx + 1].upper() != "GET":
                return False
            idx += 2
            continue
        if tok.startswith("--method="):
            if tok.split("=", 1)[1].upper() != "GET":
                return False
            idx += 1
            continue
        if tok.startswith("-X") and len(tok) > 2:
            if tok[2:].upper() != "GET":
                return False
            idx += 1
            continue
        if tok in {"-f", "-F", "--field", "--raw-field", "--input"} or tok.startswith(
            ("--field=", "--raw-field=", "--input=", "-f", "-F")
        ):
            return False
        idx += 1
    joined = " ".join(tokens)
    if re.search(r"\bgraphql\b|/pulls/\d+/merge\b|mergePullRequest|enablePullRequestAutoMerge|enqueuePullRequest", joined):
        return False
    return True


def _check_gh_api_segment(tokens: list[str]) -> str | None:
    if _is_readonly_gh_api(tokens):
        return None
    joined = " ".join(tokens)
    if re.search(r"/pulls/\d+/merge\b|mergePullRequest|enablePullRequestAutoMerge|enqueuePullRequest", joined):
        return "gh api merge/auto-merge mutations are blocked; use canonical gh pr merge <nr> --match-head-commit <sha> --squash"
    return "mutating or chained non-GET gh api invocations are blocked"


def handle_pr_gates(cmd: str, cwd: Path, repo_root: Path) -> str | None:
    if not cmd:
        return None
    tokens = _tokens_for_single_command(cmd)
    if tokens is None:
        if PR_GATE_CHAIN_RE.search(cmd):
            return "git push and gh pr commands must be direct and unchained"
        for seg in _split_shell_segments(cmd):
            try:
                seg_tokens = _strip_command_wrappers(shlex.split(seg))
            except ValueError:
                if re.search(r"\bgh\b[^\n]*\bapi\b", seg):
                    return "mutating or unparseable gh api chain is blocked"
                continue
            if not seg_tokens:
                continue
            seg_bin = Path(seg_tokens[0]).name
            if seg_bin in {"bash", "sh", "zsh", "dash"} and re.search(r"\bgh\b[^\n]*\bapi\b", seg):
                return "gh api must not run inside shell wrappers when chained"
            if seg_bin == "gh":
                sub_parts, _ = _parse_gh_invocation(seg_tokens)
                if sub_parts[:1] == ["api"]:
                    err = _check_gh_api_segment(seg_tokens)
                    if err:
                        return err
        return None

    stripped = _strip_command_wrappers(tokens)
    if not stripped:
        return None
    bin_name = Path(stripped[0]).name

    if bin_name in {"bash", "sh", "zsh", "dash"}:
        joined = " ".join(stripped[1:])
        if PR_GATE_CHAIN_RE.search(joined):
            return "git push and gh pr commands must not run inside shell wrappers"
        if re.search(r"\bgh\b[^\n]*\bapi\b", joined):
            return "gh api must not run inside shell wrappers"
        return None

    if bin_name == "git":
        parsed = _parse_git_invocation(stripped)
        if parsed and parsed[0] == "push":
            target_root = repo_root
            if parsed[2] is not None:
                override = parsed[2] if parsed[2].is_absolute() else (cwd / parsed[2])
                target_root = resolve_repo_root(override.resolve(strict=False))
            return check_git_push(parsed[1], target_root)
        return None

    if bin_name == "gh":
        sub_parts, global_repos = _parse_gh_invocation(stripped)
        if sub_parts == ["pr", "create"]:
            return check_gh_pr_create(stripped, cwd, repo_root)
        if sub_parts == ["pr", "merge"]:
            return check_gh_pr_merge(stripped, global_repos)
        if sub_parts[:1] == ["api"]:
            return _check_gh_api_segment(stripped)
    return None


def find_clang_format_18() -> str | None:
    for candidate in ("clang-format-18", "clang-format"):
        path = shutil.which(candidate)
        if not path:
            continue
        res = subprocess.run([path, "--version"], capture_output=True, text=True, check=False)
        if res.returncode == 0 and re.search(r"version 18\.", res.stdout):
            return path
    return None


def handle_post_format(args: dict[str, Any], repo_root: Path) -> int:
    raw_path = file_path_from_args(args)
    if raw_path:
        target = Path(raw_path)
        if not target.is_absolute():
            target = (repo_root / target).resolve(strict=False)
        else:
            target = target.resolve(strict=False)
        if target.is_file() and target.suffix in {".cpp", ".hpp", ".h"}:
            try:
                rel = target.relative_to(repo_root.resolve(strict=False))
            except ValueError:
                rel = None
            if rel and rel.parts and rel.parts[0] in {"main", "test"}:
                fmt = find_clang_format_18()
                if fmt:
                    subprocess.run([fmt, "-i", str(target)], capture_output=True, check=False)
    print("{}")
    return 0


def main() -> int:
    if len(sys.argv) != 2 or sys.argv[1] not in {"pre-tool-guards", "pr-gates", "post-format"}:
        print("usage: agent_hook.py <pre-tool-guards|pr-gates|post-format>", file=sys.stderr)
        return 2
    mode = sys.argv[1]
    try:
        payload, err = read_stdin_payload()
        if err or payload is None:
            if mode == "post-format":
                print("{}")
                return 0
            return emit_decision("deny", f"hook fail-closed: {err}")

        tool_name, args = extract_tool(payload)
        cwd = extract_cwd(payload, args)
        repo_root = resolve_repo_root(cwd)

        if mode == "post-format":
            return handle_post_format(args, repo_root)

        if mode == "pre-tool-guards":
            if tool_name in FILE_TOOLS:
                reason = guard_file_tool(tool_name, args, repo_root)
                return emit_decision("deny", reason) if reason else emit_decision("allow")
            if tool_name == "run_command":
                reason = guard_shell_command(command_from_args(args), cwd, repo_root)
                return emit_decision("deny", reason) if reason else emit_decision("allow")
            return emit_decision("allow")

        if mode == "pr-gates":
            if tool_name == "run_command":
                reason = handle_pr_gates(command_from_args(args), cwd, repo_root)
                return emit_decision("deny", reason) if reason else emit_decision("allow")
            return emit_decision("allow")

        return emit_decision("deny", "unknown hook mode")
    except Exception as exc:  # noqa: BLE001
        if mode == "post-format":
            print("{}")
            return 0
        return emit_decision("deny", f"hook fail-closed: {exc}")


if __name__ == "__main__":
    raise SystemExit(main())
