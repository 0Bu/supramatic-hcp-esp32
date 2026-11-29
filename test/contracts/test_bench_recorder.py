"""Exercise evidence gaps and the actual read-only HTTP/file path without physical hardware."""

import contextlib
import copy
import importlib.util
import io
import json
import os
from pathlib import Path
import stat
import tempfile
import threading
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from unittest import mock
from urllib.error import HTTPError


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("bench_recorder", ROOT / "scripts/record-bench.py")
RECORDER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(RECORDER)
ELF = "a" * 64


def sample():
    return dict(
        schema=1, version="0.2.22-dev", board="atoms3_lite_a131", elf_sha256=ELF,
        reset_reason="power_on", uptime_ms=1000, owner_age_ms=3,
        heap=dict(free_internal=177000, minimum_internal=160000, largest_internal=131072),
        stack_free_bytes=dict(hcp=1820, owner=8048, http=6880),
        hcp=dict(
            responder_ready=True, bus_seen=False, connected=False, enumeration_seen=False,
            worker_age_ms=1, contact_age_ms=None, state_age_ms=None, door_state="unknown",
            counters=dict.fromkeys(RECORDER.COUNTERS, 0),
            transport={**dict.fromkeys(RECORDER.TRANSPORT_COUNTERS, 0), "max_software_turnaround_us": 0},
        ),
        log={"entries": [{"text": "DO_NOT_PERSIST"}]},
        crash={"task": "DO_NOT_PERSIST", "backtrace": [123]},
        future_secret="DO_NOT_PERSIST",
    )


@contextlib.contextmanager
def server(responder):
    calls = []

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            calls.append((self.command, self.path))
            responder(self)

        def do_POST(self):
            length = int(self.headers.get("Content-Length", "0"))
            body = self.rfile.read(length) if length > 0 else b""
            calls.append((self.command, self.path, dict(self.headers), body))
            responder(self)

        def log_message(self, *_args):
            pass

    httpd = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    worker = threading.Thread(target=httpd.serve_forever, daemon=True)
    worker.start()
    try:
        yield f"http://127.0.0.1:{httpd.server_port}", calls
    finally:
        httpd.shutdown()
        httpd.server_close()
        worker.join()


def respond_json(handler, document):
    payload = json.dumps(document).encode()
    handler.send_response(200)
    handler.send_header("Content-Type", "application/json")
    handler.send_header("Content-Length", str(len(payload)))
    handler.end_headers()
    handler.wfile.write(payload)


class BenchRecorderTests(unittest.TestCase):
    def test_allowlist_excludes_logs_crash_and_unknown_fields_at_every_level(self):
        document = sample()
        for group in (document["heap"], document["stack_free_bytes"], document["hcp"],
                      document["hcp"]["counters"], document["hcp"]["transport"]):
            group["secret"] = "DO_NOT_PERSIST"
        selected = RECORDER.select_report(document)
        self.assertNotIn("DO_NOT_PERSIST", json.dumps(selected))
        self.assertIsNone(selected["hcp"]["contact_age_ms"])

    def test_identity_schema_and_numeric_types_are_checked(self):
        mutations = (
            ("board", "xiao"), ("elf_sha256", "a" * 9), ("schema", True),
            ("uptime_ms", -1), ("uptime_ms", 1.5), ("owner_age_ms", True),
            ("version", "private data"), ("reset_reason", "unexpected"),
        )
        for key, value in mutations:
            with self.subTest(key=key, value=value):
                document = sample()
                document[key] = value
                with self.assertRaises(ValueError):
                    RECORDER.select_report(document)
        for field, value in (("connected", 1), ("worker_age_ms", -1), ("door_state", "invalid")):
            document = sample()
            document["hcp"][field] = value
            with self.assertRaises(ValueError):
                RECORDER.select_report(document)

    def test_counter_increments_exclude_reboot_and_failed_request_gaps(self):
        observations = RECORDER.Observations(ELF)
        first = RECORDER.select_report(sample())
        observations.observe(first)
        second = copy.deepcopy(first)
        second["uptime_ms"] += 3000
        second["hcp"]["counters"]["scan_polls"] = 5
        observations.observe(second)
        observations.failure()
        third = copy.deepcopy(second)
        third["uptime_ms"] += 6000
        third["hcp"]["counters"]["scan_polls"] = 50
        self.assertEqual(observations.observe(third), ["observation_gap"])
        restarted = copy.deepcopy(first)
        self.assertEqual(observations.observe(restarted), ["uptime_regression"])
        self.assertEqual(observations.summary["counter_increments"]["counters.scan_polls"], 5)
        self.assertEqual(observations.summary["uptime_regressions"], 1)
        self.assertEqual(observations.summary["acceptance"], "not_assessed")

    def test_counter_decrease_is_not_silently_treated_as_wrap(self):
        observations = RECORDER.Observations(ELF)
        first = RECORDER.select_report(sample())
        first["hcp"]["transport"]["rx_bytes"] = (1 << 32) - 1
        observations.observe(first)
        second = RECORDER.select_report(sample())
        second["uptime_ms"] += 1000
        events = observations.observe(second)
        self.assertIn("counter_discontinuity:transport.rx_bytes", events)
        self.assertEqual(observations.summary["counter_increments"]["transport.rx_bytes"], 0)

    def test_other_elf_stops_without_merging_observations(self):
        observations = RECORDER.Observations("b" * 64)
        self.assertEqual(observations.observe(RECORDER.select_report(sample())), ["identity_mismatch"])
        self.assertEqual(observations.summary["successful_samples"], 0)

    def test_url_rejects_credentials_and_non_origin_targets(self):
        for value in ("https://device.local", "http://" + "user:example@" + "device.local",
                      "http://device.local/status", "http://device.local/?token=secret",
                      "http://device.local/#fragment", "file:" + "///tmp/test"):
            with self.subTest(value=value), self.assertRaises(ValueError):
                RECORDER.device_url(value)
        self.assertEqual(RECORDER.device_url("http://device.local/"), "http://device.local")

    def test_actual_http_uses_mcp_diagnostics_and_ignores_proxy_settings(self):
        token = "f" * 32

        def responder(handler):
            if handler.command == "GET" and handler.path == "/session":
                respond_json(handler, {"token": token})
                return
            if handler.command == "POST" and handler.path == "/mcp":
                respond_json(handler, {
                    "jsonrpc": "2.0",
                    "id": 1,
                    "result": {"content": [{"type": "text", "text": json.dumps(sample())}], "isError": False},
                })
                return
            handler.send_response(404)
            handler.end_headers()

        with server(responder) as (url, calls):
            with mock.patch.dict(os.environ, {"http_proxy": "http://127.0.0.1:1", "no_proxy": ""}):
                result = RECORDER.fetch_report(url, 2)
            self.assertEqual(calls[0], ("GET", "/session"))
            method, path, headers, body = calls[1]
            self.assertEqual((method, path), ("POST", "/mcp"))
            self.assertEqual(headers.get("X-Setup-Token"), token)
            self.assertEqual(headers.get("Origin"), url)
            self.assertEqual(json.loads(body), {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "tools/call",
                "params": {"name": "get_diagnostics", "arguments": {}},
            })
            self.assertEqual(result["elf_sha256"], ELF)

    def test_redirect_is_not_followed(self):
        def redirect(handler):
            handler.send_response(302)
            handler.send_header("Location", "/pairing")
            handler.end_headers()

        with server(redirect) as (url, calls):
            with self.assertRaises(HTTPError):
                RECORDER.fetch_report(url, 2)
            self.assertEqual(calls, [("GET", "/session")])

    def test_oversize_and_wrong_content_type_are_rejected(self):
        token = "f" * 32

        def respond(handler):
            if handler.command == "GET" and handler.path == "/session":
                respond_json(handler, {"token": token})
                return
            handler.send_response(200)
            handler.send_header("Content-Type", "application/json")
            handler.end_headers()
            handler.wfile.write(b" " * 65537)

        with server(respond) as (url, _calls), self.assertRaises(ValueError):
            RECORDER.fetch_report(url, 2)

        def html(handler):
            if handler.command == "GET" and handler.path == "/session":
                respond_json(handler, {"token": token})
                return
            handler.send_response(200)
            handler.send_header("Content-Type", "text/html")
            handler.end_headers()
        with server(html) as (url, _calls), self.assertRaises(ValueError):
            RECORDER.fetch_report(url, 2)

    def run_main(self, path, url="http://127.0.0.1:1", **options):
        args = ["record-bench.py", url, "--expect-elf", ELF, "--output", str(path), "--duration", "0.01"]
        for key, value in options.items():
            args.extend(["--" + key.replace("_", "-"), str(value)])
        with mock.patch("sys.argv", args), contextlib.redirect_stdout(io.StringIO()):
            return RECORDER.main()

    def test_cli_writes_private_exclusive_evidence_and_summary(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "observations.jsonl"
            with mock.patch.object(RECORDER, "fetch_report", return_value=RECORDER.select_report(sample())):
                self.assertEqual(self.run_main(path), 0)
            contents = path.read_text()
            self.assertNotIn("DO_NOT_PERSIST", contents)
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)
            records = [json.loads(line) for line in contents.splitlines()]
            self.assertEqual([record["type"] for record in records], ["run", "sample", "summary"])
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                self.run_main(path)
            self.assertEqual(path.read_text(), contents)
            link = Path(directory) / "link.jsonl"
            link.symlink_to(path)
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                self.run_main(link)
            self.assertEqual(path.read_text(), contents)

    def test_cli_records_errors_without_raw_body_and_preserves_summary(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "failure.jsonl"
            with mock.patch.object(RECORDER, "fetch_report", side_effect=ValueError("DO_NOT_PERSIST")):
                self.assertEqual(self.run_main(path), 1)
            contents = path.read_text()
            self.assertNotIn("DO_NOT_PERSIST", contents)
            summary = json.loads(contents.splitlines()[-1])
            self.assertEqual(summary["failed_requests"], 1)
            self.assertEqual(summary["successful_samples"], 0)
            self.assertEqual(summary["observation_gaps"], 1)

    def test_cli_stops_on_other_elf_and_retains_interrupt_summary(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "identity.jsonl"
            document = RECORDER.select_report(sample())
            document["elf_sha256"] = "b" * 64
            with mock.patch.object(RECORDER, "fetch_report", return_value=document) as fetch, \
                 mock.patch.object(RECORDER.time, "sleep") as sleep:
                self.assertEqual(self.run_main(path, duration=60), 2)
                self.assertEqual(fetch.call_count, 1)
                sleep.assert_not_called()
            records = [json.loads(line) for line in path.read_text().splitlines()]
            self.assertEqual(records[1]["events"], ["identity_mismatch"])
            self.assertEqual(records[-1]["identity_mismatches"], 1)
            path = Path(directory) / "interrupted.jsonl"
            with mock.patch.object(RECORDER, "fetch_report", side_effect=KeyboardInterrupt):
                self.assertEqual(self.run_main(path), 130)
            summary = json.loads(path.read_text().splitlines()[-1])
            self.assertTrue(summary["interrupted"])

    def test_cli_rejects_nonfinite_and_out_of_bound_timing_before_file_creation(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "invalid.jsonl"
            for options in (dict(duration="nan"), dict(duration="inf"), dict(duration=86401),
                            dict(interval=0.9), dict(timeout=11)):
                with self.subTest(options=options), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                    self.run_main(path, **options)
                self.assertFalse(path.exists())


if __name__ == "__main__":
    unittest.main()
