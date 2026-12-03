#!/usr/bin/env python3
"""Record read-only LAN observations; never approve electrical or wire timing acceptance."""

from __future__ import annotations

import argparse
import datetime as dt
import http.client
import json
import math
import os
from pathlib import Path
import re
import signal
import sys
import time
from urllib import error, parse, request


BOARD = "atoms3_lite_a131"
SHA256 = re.compile(r"[0-9a-f]{64}")
COUNTERS = (
    "accepted_requests", "broadcasts", "scan_polls", "status_polls", "empty_polls",
    "replies_generated", "exceptions", "malformed_frames", "crc_errors", "foreign_frames",
    "output_too_small",
)
TRANSPORT_COUNTERS = ("rx_bytes", "rx_overflows", "rx_driver_errors", "tx_errors", "replies_queued")


def number(value: object, maximum: int = (1 << 64) - 1, nullable: bool = False) -> int | None:
    if nullable and value is None:
        return None
    if type(value) is not int or not 0 <= value <= maximum:
        raise ValueError("invalid numeric field")
    return value


def fields(document: object, names: tuple[str, ...], maximum: int = (1 << 32) - 1) -> dict:
    if not isinstance(document, dict):
        raise ValueError("invalid diagnostics group")
    return {name: number(document[name], maximum) for name in names}


def select_report(document: object) -> dict:
    """Keep a typed allowlist, excluding logs, raw crash details and all unknown fields."""
    if not isinstance(document, dict) or type(document.get("schema")) is not int or document["schema"] != 1:
        raise ValueError("unsupported diagnostics schema")
    if document.get("board") != BOARD:
        raise ValueError("unexpected firmware board profile")
    if not isinstance(document.get("elf_sha256"), str) or not SHA256.fullmatch(document["elf_sha256"]):
        raise ValueError("invalid firmware identity")
    if not isinstance(document.get("version"), str) or not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9.+_-]{0,63}", document["version"]):
        raise ValueError("invalid version")
    if document.get("reset_reason") not in (
        "power_on", "external", "software", "panic", "interrupt_watchdog", "task_watchdog",
        "watchdog", "deep_sleep", "brownout", "sdio", "usb", "jtag", "efuse", "power_glitch",
        "cpu_lockup", "unknown",
    ):
        raise ValueError("invalid reset reason")
    hcp = document["hcp"]
    if not isinstance(hcp, dict):
        raise ValueError("invalid hcp diagnostics group")
    result = {name: document[name] for name in ("schema", "version", "board", "elf_sha256", "reset_reason")}
    result.update(
        uptime_ms=number(document["uptime_ms"]),
        owner_age_ms=number(document["owner_age_ms"], nullable=True),
        heap=fields(document["heap"], ("free_internal", "minimum_internal", "largest_internal")),
        stack_free_bytes=fields(document["stack_free_bytes"], ("hcp", "owner", "http")),
    )
    bus = {}
    for name in ("responder_ready", "bus_seen", "connected", "enumeration_seen"):
        if type(hcp[name]) is not bool:
            raise ValueError("invalid bus flag")
        bus[name] = hcp[name]
    for name in ("worker_age_ms", "contact_age_ms", "state_age_ms"):
        bus[name] = number(hcp[name], nullable=True)
    if hcp["door_state"] not in (
        "unknown", "open", "closed", "opening", "closing", "stopped", "half_open", "vent",
        "moving_to_half", "moving_to_vent",
    ):
        raise ValueError("invalid door state")
    bus["door_state"] = hcp["door_state"]
    bus["counters"] = fields(hcp["counters"], COUNTERS)
    bus["transport"] = fields(hcp["transport"], TRANSPORT_COUNTERS)
    bus["transport"]["max_software_turnaround_us"] = number(hcp["transport"]["max_software_turnaround_us"])
    result["hcp"] = bus
    return result


class NoRedirect(request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def device_url(value: str) -> str:
    parsed = parse.urlsplit(value)
    if parsed.scheme != "http" or not parsed.hostname or parsed.username is not None or \
       parsed.password is not None or parsed.path not in ("", "/") or parsed.query or parsed.fragment:
        raise ValueError("use an HTTP device origin without credentials, path, query or fragment")
    if parsed.port is not None and not 1 <= parsed.port <= 65535:
        raise ValueError("invalid device port")
    return parse.urlunsplit(("http", parsed.netloc, "", "", ""))


def read_bounded_json(opener, req: request.Request, deadline: float, label: str) -> object:
    remaining = deadline - time.monotonic()
    if remaining <= 0:
        raise TimeoutError(f"{label} deadline")
    try:
        response = opener.open(req, timeout=remaining)
    except error.HTTPError as exc:
        exc.close()
        raise
    with response:
        if response.status != 200 or response.headers.get_content_type() != "application/json":
            raise ValueError(f"unexpected {label} response")
        body = bytearray()
        while True:
            if time.monotonic() >= deadline:
                raise TimeoutError(f"{label} deadline")
            chunk = response.read1(min(4096, 65537 - len(body)))
            if not chunk:
                break
            body.extend(chunk)
            if len(body) > 65536:
                raise ValueError(f"{label} response too large")
    return json.loads(body)


def fetch_report(url: str, timeout: float) -> dict:
    # Ignore host proxy settings and reject redirects. Only GET /session and POST /mcp are used.
    opener = request.build_opener(request.ProxyHandler({}), NoRedirect())
    deadline = time.monotonic() + timeout
    session = read_bounded_json(
        opener,
        request.Request(url + "/session", method="GET", headers={"Accept": "application/json"}),
        deadline,
        "session",
    )
    if not isinstance(session, dict) or not isinstance(session.get("token"), str) or \
       not re.fullmatch(r"[0-9a-f]{32}", session["token"]):
        raise ValueError("invalid session token")
    payload = json.dumps({
        "jsonrpc": "2.0",
        "id": 1,
        "method": "tools/call",
        "params": {"name": "get_diagnostics", "arguments": {}},
    }).encode("utf-8")
    req = request.Request(
        url + "/mcp",
        data=payload,
        method="POST",
        headers={
            "Accept": "application/json",
            "Content-Type": "application/json",
            "Origin": url,
            "X-Setup-Token": session["token"],
        },
    )
    envelope = read_bounded_json(opener, req, deadline, "diagnostics")
    if not isinstance(envelope, dict) or envelope.get("jsonrpc") != "2.0" or \
       envelope.get("id") != 1 or "error" in envelope:
        raise ValueError("invalid MCP diagnostics envelope")
    result = envelope.get("result")
    if not isinstance(result, dict) or result.get("isError") is not False:
        raise ValueError("MCP diagnostics tool error")
    content = result.get("content")
    if not isinstance(content, list) or len(content) != 1 or \
       not isinstance(content[0], dict) or content[0].get("type") != "text" or \
       not isinstance(content[0].get("text"), str):
        raise ValueError("invalid MCP diagnostics content")
    return select_report(json.loads(content[0]["text"]))


class Observations:
    def __init__(self, expected_elf: str):
        self.expected_elf = expected_elf
        self.previous = None
        self.gap = False
        self.summary = dict(
            successful_samples=0, failed_requests=0, identity_mismatches=0,
            uptime_regressions=0, observation_gaps=0, counter_discontinuities=0,
            bus_seen_in_any_sample=False, acceptance="not_assessed",
            counter_increments={}, minimum_heap_bytes={}, minimum_stack_free_bytes={},
        )

    def failure(self):
        self.summary["failed_requests"] += 1
        if not self.gap:
            self.summary["observation_gaps"] += 1
        self.gap = True

    def observe(self, report: dict) -> list[str]:
        if report["elf_sha256"] != self.expected_elf:
            self.summary["identity_mismatches"] += 1
            return ["identity_mismatch"]
        events = []
        previous = self.previous
        if self.gap:
            events.append("observation_gap")
        if previous and report["uptime_ms"] < previous["uptime_ms"]:
            events.append("uptime_regression")
            self.summary["uptime_regressions"] += 1
        continuous = previous is not None and not self.gap and "uptime_regression" not in events
        for group, names in (("counters", COUNTERS), ("transport", TRANSPORT_COUNTERS)):
            for name in names:
                key = group + "." + name
                self.summary["counter_increments"].setdefault(key, 0)
                if continuous:
                    delta = report["hcp"][group][name] - previous["hcp"][group][name]
                    if delta < 0:
                        events.append("counter_discontinuity:" + key)
                        self.summary["counter_discontinuities"] += 1
                    else:
                        self.summary["counter_increments"][key] += delta
        for group, destination in (("heap", "minimum_heap_bytes"), ("stack_free_bytes", "minimum_stack_free_bytes")):
            for name, value in report[group].items():
                minima = self.summary[destination]
                minima[name] = min(minima.get(name, value), value)
        self.summary["successful_samples"] += 1
        self.summary["bus_seen_in_any_sample"] |= report["hcp"]["bus_seen"]
        self.previous, self.gap = report, False
        return events


def positive(value: str) -> float:
    parsed = float(value)
    if not math.isfinite(parsed) or parsed <= 0:
        raise argparse.ArgumentTypeError("must be finite and positive")
    return parsed


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("url", help="device origin, preferably its numeric LAN IP")
    parser.add_argument("--expect-elf", required=True, help="full running ELF SHA256 from the verified artifact")
    parser.add_argument("--output", type=Path, required=True, help="new JSONL file; parent directory must exist")
    parser.add_argument("--duration", type=positive, default=60, help="seconds, maximum 86400 (default: 60)")
    parser.add_argument("--interval", type=positive, default=3, help="seconds, minimum 1 (default: 3)")
    parser.add_argument("--timeout", type=positive, default=2, help="request seconds, maximum 10 (default: 2)")
    args = parser.parse_args()
    try:
        url = device_url(args.url)
        if not SHA256.fullmatch(args.expect_elf) or args.duration > 86400 or args.interval < 1 or args.timeout > 10:
            raise ValueError("invalid identity or timing bound")
        # Exclusive creation prevents overwriting previous evidence, including through symlinks.
        fd = os.open(args.output, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    observations = Observations(args.expect_elf)
    interrupted = False
    previous_sigterm = signal.getsignal(signal.SIGTERM)

    def handle_sigterm(_signum, _frame):
        raise KeyboardInterrupt

    signal.signal(signal.SIGTERM, handle_sigterm)
    started = time.monotonic()
    with os.fdopen(fd, "w", encoding="utf-8") as output:
        def emit(document):
            output.write(json.dumps(document, separators=(",", ":")) + "\n")
            output.flush()

        emit(dict(type="run", schema=1, device_url=url, expected_elf_sha256=args.expect_elf,
                  started_utc=dt.datetime.now(dt.timezone.utc).isoformat(),
                  duration_s=args.duration, interval_s=args.interval, timeout_s=args.timeout))
        try:
            while True:
                before = time.monotonic()
                remaining = args.duration - (before - started)
                if remaining <= 0:
                    break
                record = dict(type="sample", elapsed_ms=round((before - started) * 1000))
                try:
                    report = fetch_report(url, min(args.timeout, remaining))
                    events = observations.observe(report)
                    record.update(observation=report, events=events)
                except error.HTTPError as exc:
                    observations.failure()
                    record.update(error="http_error", http_status=exc.code)
                except (OSError, ValueError, KeyError, TypeError, RecursionError,
                        http.client.HTTPException, error.URLError):
                    observations.failure()
                    record.update(error="request_or_report_error")
                record["request_duration_ms"] = round((time.monotonic() - before) * 1000)
                emit(record)
                if observations.summary["identity_mismatches"]:
                    break
                remaining = started + args.duration - time.monotonic()
                if remaining <= 0:
                    break
                time.sleep(min(args.interval, remaining))
        except KeyboardInterrupt:
            interrupted = True
        finally:
            signal.signal(signal.SIGTERM, previous_sigterm)
        summary = dict(type="summary", **observations.summary,
                       elapsed_ms=round((time.monotonic() - started) * 1000), interrupted=interrupted)
        emit(summary)
        os.fsync(output.fileno())
    print(json.dumps(summary, sort_keys=True))
    return 130 if interrupted else 2 if summary["identity_mismatches"] else 1 if summary["failed_requests"] else 0


if __name__ == "__main__":
    sys.exit(main())
