#!/usr/bin/env python3
"""Shared path classifiers, hygiene scanner, local receipt, and PR stamp validator."""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import fnmatch
import json
from pathlib import Path, PurePosixPath
import re
import subprocess
import sys
from typing import Iterable


FIRMWARE_EXACT = {
    "CMakeLists.txt",
    "sdkconfig.defaults",
    "partitions.csv",
    "version.txt",
    "esp-idf-toolchain.txt",
    "esp-matter-toolchain.txt",
    "security/ota-public-key.txt",
    "scripts/ci-build-all.sh",
    "scripts/ci-build-ulp-bridge.sh",
    "scripts/idf-docker.sh",
    "scripts/idf-version.sh",
    "scripts/matter-docker.sh",
    "scripts/matter-ninja.sh",
    "scripts/check-target-build.py",
    "scripts/check-wifi-policy-link.py",
    "scripts/check-product-ulp.py",
    "scripts/check-ulp-poc.py",
    "scripts/product-ulp-contract.py",
    "scripts/check-managed-lock.py",
    "scripts/check-rtc-abi.py",
    "scripts/fetch-components.py",
    "scripts/ota_version.py",
    "scripts/prepare-ulp-handoff.py",
    "scripts/prepare-ulp-resident.py",
    "scripts/ulp-owner-contract.py",
}

FIRMWARE_PREFIXES = (
    "main/",
    "profiles/",
    "integrations/",
)

MOTION_EXACT = {
    "main/logic/door_receipt.hpp",
    "main/logic/door_target.hpp",
    "main/logic/garage_commands.hpp",
    "main/logic/garage_state.hpp",
    "main/logic/hcp_rtu.hpp",
    "main/logic/hcp_uap1.hpp",
    "main/logic/homekit_mapping.hpp",
    "main/logic/light_target.hpp",
    "main/logic/matter_closure_mapping.hpp",
    "main/logic/ulp_continuation.hpp",
    "main/ota.cpp",
    "main/provisioning.cpp",
    "main/ulp_flash_probe.cpp",
    "main/ulp_update_guard.cpp",
    "main/www/ui.html",
}

MOTION_PREFIXES = (
    "main/hcp_bus",
    "main/hcp_ulp",
    "main/homekit_adapter",
    "main/matter_setup",
    "main/ulp/",
)

HEAP_EXACT = {
    "main/logic/mcp.hpp",
    "main/logic/ota_policy.hpp",
    "sdkconfig.defaults",
    "partitions.csv",
}

HEAP_GLOBS = (
    "main/logic/diagnostic_*",
    "profiles/*/sdkconfig.defaults",
)

HOST_CODE_SCRIPTS = {
    ".clang-format",
    "scripts/host-test-lib.sh",
    "scripts/check-sanitizer-tripwires.py",
    "scripts/run-mock-tests.sh",
    "scripts/run-runtime-integration-tests.sh",
    "scripts/run-sanitizer-tests.sh",
    "scripts/run-format-check.sh",
    "scripts/extract-hap-bulk-read.py",
    "scripts/run-ulp-poc.py",
}

HOST_CODE_SUFFIXES = (".cpp", ".hpp", ".h", ".c", ".mjs", ".js", ".html")

ULP_BRIDGE_EXACT = {
    "version.txt",
    "partitions.csv",
    "sdkconfig.defaults",
    "esp-idf-toolchain.txt",
    "esp-matter-toolchain.txt",
    "security/ota-public-key.txt",
    "main/logic/ota_policy.hpp",
    "main/logic/ulp_continuation.hpp",
    "scripts/ci-build-ulp-bridge.sh",
    "scripts/check-product-ulp.py",
    "scripts/check-ulp-poc.py",
    "scripts/product-ulp-contract.py",
    "scripts/check-managed-lock.py",
    "scripts/check-rtc-abi.py",
    "scripts/ota-artifact.py",
    "scripts/verify-ota-artifact.py",
    "scripts/sign-ota.sh",
    "scripts/ulp-owner-contract.py",
    "scripts/ota_version.py",
}

ULP_BRIDGE_PREFIXES = (
    "main/ulp/",
    "main/hcp_ulp",
    "main/ulp_",
    "main/ota",
    "patches/",
    "profiles/",
    "scripts/prepare-ulp-",
)

CONFLICT_RE = re.compile(r"^(?:<{7}(?: |\t|$)|={7}$|>{7}(?: |\t|$))")


def normalize_path(path: str) -> str:
    value = path.strip().replace("\\", "/")
    while value.startswith("./"):
        value = value[2:]
    return value


def is_firmware_relevant(paths: Iterable[str]) -> bool:
    for raw in paths:
        path = normalize_path(raw)
        if not path:
            continue
        if path in FIRMWARE_EXACT:
            return True
        if path.startswith(FIRMWARE_PREFIXES):
            if path.startswith("main/") and path.endswith(".md"):
                continue
            return True
        if path.startswith(("dependencies.lock", "patches/")):
            return True
    return False


def needs_host_code_checks(paths: Iterable[str]) -> bool:
    normalized = [normalize_path(p) for p in paths if normalize_path(p)]
    if is_firmware_relevant(normalized) or needs_ulp_bridge(normalized):
        return True
    for path in normalized:
        if path.startswith("test/") and not path.startswith("test/contracts/"):
            return True
        if path.endswith(HOST_CODE_SUFFIXES):
            return True
        if path in HOST_CODE_SCRIPTS or (path.startswith("scripts/test-") and path.endswith(".sh")):
            return True
    return False


def needs_ulp_bridge(paths: Iterable[str]) -> bool:
    for raw in paths:
        path = normalize_path(raw)
        if not path:
            continue
        if path in ULP_BRIDGE_EXACT or path.startswith(ULP_BRIDGE_PREFIXES):
            return True
        if path.startswith("dependencies.lock"):
            return True
    return False


def needs_motion_audit(paths: Iterable[str]) -> bool:
    for raw in paths:
        path = normalize_path(raw)
        if not path:
            continue
        if path in MOTION_EXACT or path.startswith(MOTION_PREFIXES):
            return True
    return False


def needs_heap_review(paths: Iterable[str]) -> bool:
    for raw in paths:
        path = normalize_path(raw)
        if not path:
            continue
        if path in HEAP_EXACT or path.startswith("integrations/"):
            return True
        posix = PurePosixPath(path)
        if posix.parent == PurePosixPath("main") and posix.suffix in {".cpp", ".hpp"}:
            return True
        if any(fnmatch.fnmatchcase(path, pattern) for pattern in HEAP_GLOBS):
            return True
    return False


def required_stamps(changed_files: Iterable[str]) -> list[str]:
    files = [normalize_path(p) for p in changed_files if normalize_path(p)]
    stamps = ["local-checks", "project-review"]
    if needs_motion_audit(files):
        stamps.append("hcp-motion-audit")
    if needs_heap_review(files):
        stamps.append("heap-safety-review")
    return stamps


def validate_pr_body(body: str, head_sha: str, changed_files: Iterable[str]) -> list[str]:
    """Validate required SHA-bound PR checkboxes; return list of failure messages."""
    if not re.fullmatch(r"[0-9a-f]{40}", head_sha or ""):
        return ["HEAD SHA must be a 40-character lowercase hex string"]
    errors: list[str] = []
    text = body or ""
    for stamp in required_stamps(changed_files):
        pattern = re.compile(
            rf"(?im)^\s*-\s*\[([ xX])\]\s+`?\${re.escape(stamp)}`?\b[^@\n]*@\s*([0-9a-f]{{40}})\b"
        )
        matches = list(pattern.finditer(text))
        checked_shas = [m.group(2).lower() for m in matches if m.group(1).lower() == "x"]
        if not checked_shas:
            errors.append(
                f"missing checked `${stamp}` stamp for head {head_sha} "
                f"(expected `- [x] `${stamp}` ... @ {head_sha}`)"
            )
            continue
        stale = [sha for sha in checked_shas if sha != head_sha]
        if stale:
            errors.append(f"stale `${stamp}` stamp SHA(s) {', '.join(stale)} != {head_sha}")
    return errors


def format_pr_checklist(
    head_sha: str,
    changed_files: Iterable[str],
    *,
    firmware_checked: bool = False,
    sanitizers_checked: bool = False,
    ulp_bridge_checked: bool = False,
) -> str:
    files = [normalize_path(p) for p in changed_files if normalize_path(p)]
    if ulp_bridge_checked:
        mode = "tier-3 full+ulp-bridge"
    elif firmware_checked:
        mode = "tier-2 firmware+ulp"
    elif sanitizers_checked:
        mode = "tier-2 host+sanitizers"
    else:
        mode = "tier-1 docs/contracts"
    lines = [
        f"- [x] `$local-checks` passed ({mode}) @ {head_sha}",
        f"- [ ] `$project-review` clean @ {head_sha}",
    ]
    if needs_motion_audit(files):
        lines.append(f"- [ ] `$hcp-motion-audit` clean @ {head_sha}")
    if needs_heap_review(files):
        lines.append(f"- [ ] `$heap-safety-review` clean @ {head_sha}")
    return "\n".join(lines)


def run_git(repo_root: Path, *args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["git", "-C", str(repo_root), *args],
        capture_output=True,
        text=True,
        check=False,
    )


def resolve_base_ref(repo_root: Path, requested: str | None = None) -> str | None:
    if requested is not None:
        if not requested.strip():
            raise ValueError("base ref cannot be empty")
        res = run_git(repo_root, "rev-parse", "--verify", "--quiet", requested)
        if res.returncode != 0:
            raise ValueError(f"unknown base ref: {requested}")
        return requested
    for ref in ("origin/main", "main"):
        res = run_git(repo_root, "rev-parse", "--verify", "--quiet", ref)
        if res.returncode == 0:
            return ref
    raise ValueError("cannot resolve origin/main or main; pass --base <ref>")


def collect_changed_files(repo_root: Path, base_ref: str | None = None) -> list[str]:
    files: set[str] = set()
    base = resolve_base_ref(repo_root, base_ref)
    if base:
        diff_committed = run_git(repo_root, "diff", "--name-only", f"{base}...HEAD")
        if diff_committed.returncode == 0:
            files.update(line.strip() for line in diff_committed.stdout.splitlines() if line.strip())
    for extra in (
        ("diff", "--name-only"),
        ("diff", "--name-only", "--cached"),
        ("ls-files", "--others", "--exclude-standard"),
    ):
        res = run_git(repo_root, *extra)
        if res.returncode == 0:
            files.update(line.strip() for line in res.stdout.splitlines() if line.strip())
    return sorted(normalize_path(p) for p in files if normalize_path(p))


def _scan_line_for_hygiene(path: str, lineno: int | str, text: str) -> list[str]:
    if CONFLICT_RE.match(text):
        return [f"{path}:{lineno}: merge conflict marker detected"]
    return []


def scan_unified_diff(diff_text: str) -> list[str]:
    findings: list[str] = []
    current_file = ""
    current_line = 0
    for raw_line in diff_text.splitlines():
        if raw_line.startswith("+++ "):
            target = raw_line[4:].strip()
            current_file = normalize_path(target[2:] if target.startswith("b/") else target)
            continue
        if raw_line.startswith("@@ "):
            m = re.search(r"\+(\d+)", raw_line)
            current_line = int(m.group(1)) if m else 1
            continue
        if raw_line.startswith("+") and not raw_line.startswith("+++"):
            if current_file and current_file != "/dev/null":
                findings.extend(_scan_line_for_hygiene(current_file, current_line, raw_line[1:]))
            current_line += 1
        elif not raw_line.startswith("-"):
            current_line += 1
    return findings


def check_hygiene(repo_root: Path, base_ref: str | None = None) -> list[str]:
    findings: list[str] = []
    base = resolve_base_ref(repo_root, base_ref)
    diff_specs: list[tuple[str, ...]] = [("diff", "--unified=0"), ("diff", "--unified=0", "--cached")]
    if base:
        diff_specs.insert(0, ("diff", "--unified=0", f"{base}...HEAD"))
    for spec in diff_specs:
        res = run_git(repo_root, *spec)
        if res.returncode == 0 and res.stdout:
            findings.extend(scan_unified_diff(res.stdout))

    untracked = run_git(repo_root, "ls-files", "--others", "--exclude-standard")
    if untracked.returncode == 0:
        for rel in untracked.stdout.splitlines():
            norm = normalize_path(rel)
            if not norm:
                continue
            target = repo_root / norm
            if not target.is_file() or target.is_symlink() or target.stat().st_size > 1024 * 1024:
                continue
            try:
                content = target.read_text(encoding="utf-8")
            except UnicodeDecodeError:
                continue
            for idx, line in enumerate(content.splitlines(), 1):
                findings.extend(_scan_line_for_hygiene(norm, idx, line))
    return list(dict.fromkeys(findings))


def receipt_path(repo_root: Path) -> Path:
    res = run_git(repo_root, "rev-parse", "--git-dir")
    if res.returncode != 0 or not res.stdout.strip():
        raise ValueError("not inside a git repository")
    git_dir = Path(res.stdout.strip())
    if not git_dir.is_absolute():
        git_dir = (repo_root / git_dir).resolve()
    return git_dir / "supramatic-local-checks.json"


def write_receipt(
    repo_root: Path,
    head_sha: str,
    base_ref: str,
    firmware_required: bool,
    firmware_checked: bool,
    suites: list[str],
    *,
    host_code_required: bool | None = None,
    sanitizers_checked: bool | None = None,
    ulp_bridge_required: bool | None = None,
    ulp_bridge_checked: bool | None = None,
) -> Path:
    path = receipt_path(repo_root)
    payload = {
        "schema": 1,
        "head_sha": head_sha,
        "base_ref": base_ref,
        "host_code_required": firmware_required if host_code_required is None else host_code_required,
        "sanitizers_checked": firmware_checked if sanitizers_checked is None else sanitizers_checked,
        "firmware_required": firmware_required,
        "firmware_checked": firmware_checked,
        "ulp_bridge_required": firmware_required if ulp_bridge_required is None else ulp_bridge_required,
        "ulp_bridge_checked": firmware_checked if ulp_bridge_checked is None else ulp_bridge_checked,
        "suites": suites,
        "timestamp_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    }
    path.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
    return path


def verify_receipt(repo_root: Path, expected_head: str, changed_files: Iterable[str]) -> tuple[bool, str]:
    try:
        path = receipt_path(repo_root)
    except ValueError as exc:
        return False, str(exc)
    if not path.is_file():
        return False, f"missing local check receipt ({path.name}); run scripts/check-local.sh first"
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        return False, f"unreadable local check receipt: {exc}"
    if data.get("head_sha") != expected_head:
        return (
            False,
            f"local check receipt is for {data.get('head_sha')}, expected HEAD {expected_head}; rerun scripts/check-local.sh",
        )
    if needs_host_code_checks(changed_files):
        if "sanitizers_checked" in data:
            sanitizers_ok = bool(data.get("sanitizers_checked"))
        else:
            suites = data.get("suites")
            suite_ok = isinstance(suites, list) and "sanitizers-linux" in suites
            sanitizers_ok = suite_ok or bool(data.get("firmware_checked"))
        if not sanitizers_ok:
            return (
                False,
                "host-code/firmware files changed, but local receipt omitted Linux sanitizers; rerun scripts/check-local.sh",
            )
    if is_firmware_relevant(changed_files) and not bool(data.get("firmware_checked")):
        return (
            False,
            "firmware-relevant files changed, but local receipt recorded host-only checks; rerun scripts/check-local.sh --firmware",
        )
    if needs_ulp_bridge(changed_files):
        bridge_ok = data.get("ulp_bridge_checked") if "ulp_bridge_checked" in data else data.get("firmware_checked")
        if not bool(bridge_ok):
            return (
                False,
                "ULP/OTA/profile/toolchain files changed, but local receipt omitted ULP bridge checks; rerun scripts/check-local.sh --full",
            )
    return True, "local check receipt verified"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo-root", type=Path, default=Path.cwd())
    parser.add_argument("--base", default=None)
    parser.add_argument("--check-hygiene", action="store_true")
    parser.add_argument("--classify", action="store_true")
    parser.add_argument("--write-receipt", action="store_true")
    parser.add_argument("--print-checklist", action="store_true")
    parser.add_argument("--head", default="")
    parser.add_argument("--firmware-checked", choices=("true", "false"), default="false")
    parser.add_argument("--sanitizers-checked", choices=("true", "false"), default="false")
    parser.add_argument("--ulp-bridge-checked", choices=("true", "false"), default="false")
    parser.add_argument("--suites", default="")
    args = parser.parse_args()

    repo_root = args.repo_root.resolve()
    try:
        if args.check_hygiene:
            findings = check_hygiene(repo_root, args.base)
            if findings:
                for item in findings:
                    print(f"hygiene: {item}", file=sys.stderr)
                return 1
            print("hygiene: clean")
            return 0

        changed = collect_changed_files(repo_root, args.base)
    except ValueError as exc:
        print(f"pr_gate_lib: {exc}", file=sys.stderr)
        return 2

    if args.classify:
        print(
            json.dumps(
                {
                    "changed_files": changed,
                    "host_code_checks": needs_host_code_checks(changed),
                    "firmware_relevant": is_firmware_relevant(changed),
                    "ulp_bridge_required": needs_ulp_bridge(changed),
                    "motion_audit": needs_motion_audit(changed),
                    "heap_review": needs_heap_review(changed),
                    "required_stamps": required_stamps(changed),
                },
                indent=2,
            )
        )
        return 0

    if args.write_receipt:
        head = args.head or run_git(repo_root, "rev-parse", "HEAD").stdout.strip()
        base = resolve_base_ref(repo_root, args.base) or "HEAD"
        suites = [s for s in args.suites.split(",") if s]
        out = write_receipt(
            repo_root,
            head,
            base,
            is_firmware_relevant(changed),
            args.firmware_checked == "true",
            suites,
            host_code_required=needs_host_code_checks(changed),
            sanitizers_checked=(args.sanitizers_checked == "true"),
            ulp_bridge_required=needs_ulp_bridge(changed),
            ulp_bridge_checked=(args.ulp_bridge_checked == "true"),
        )
        print(f"receipt: wrote {out}")
        return 0

    if args.print_checklist:
        head = args.head or run_git(repo_root, "rev-parse", "HEAD").stdout.strip()
        print(
            format_pr_checklist(
                head,
                changed,
                firmware_checked=(args.firmware_checked == "true"),
                sanitizers_checked=(args.sanitizers_checked == "true"),
                ulp_bridge_checked=(args.ulp_bridge_checked == "true"),
            )
        )
        return 0

    parser.print_help()
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
