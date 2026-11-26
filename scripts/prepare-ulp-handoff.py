#!/usr/bin/env python3
"""Prepare/read an offline A->B ULP handoff. Never flashes or starts product OTA."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import secrets
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("ulp_runner", ROOT / "scripts/run-ulp-poc.py")
runner = importlib.util.module_from_spec(spec)
spec.loader.exec_module(runner)


def verified_bundle(path):
    manifest = json.loads(path.read_text())
    if manifest.get("board") != "atoms3_lite_a131" or manifest.get("owner_schema") != 2 or \
       manifest.get("ota_enabled") is not False or manifest.get("signature_verified") is not True:
        raise ValueError("not a signed isolated owner-ABI image")
    filename = manifest.get("signed_file", "")
    if Path(filename).name != filename or not filename.endswith(".bin"):
        raise ValueError("invalid signed image filename")
    image = path.parent / filename
    raw = image.read_bytes()
    if hashlib.sha256(raw).hexdigest() != manifest["signed_sha256"] or \
       len(raw) != manifest["signed_bytes"] or len(raw) > 0x380000 or \
       raw[0xb0:0xd0].hex() != manifest["elf_sha256"] or \
       raw[0x30:0x50].split(b"\0")[0] != manifest["version"].encode() or \
       b"SMHCP-OTA-v1" in raw:
        raise ValueError("image/manifest mismatch")
    if hashlib.sha256(raw[:manifest["app_bytes"]]).hexdigest() != manifest["app_sha256"]:
        raise ValueError("unsigned application prefix changed")
    subprocess.run([sys.executable, "-m", "espsecure", "verify-signature", "--version", "2",
                    "--keyfile", str(ROOT / "security/ota-public-key.txt"), str(image)],
                   check=True, capture_output=True, text=True)
    return manifest


def compatible(a, b):
    return (a.get("generation") == 1 and b.get("generation") == 2 and
            a.get("version") == "0.0.2-ulp-poc" and b.get("version") == "0.0.3-ulp-poc" and
            re.fullmatch("[0-9a-f]{64}", a.get("owner_contract_sha256", "")) is not None and
            a.get("elf_sha256") != b.get("elf_sha256") and
            all(a.get(k) == b.get(k) and a.get(k) is not None for k in
                ("owner_contract_sha256", "owner_schema", "ulp_sha256", "ulp_bytes", "guard_address",
                 "guard_bytes", "source_inputs_sha256", "board")))


def handoff_result(row, prepared, a, b, mac):
    if not runner.identity(row, b, mac) or row.get("hcp_enabled") != 0 or row.get("reset_reason") not in (3, 11):
        return False
    proof = row.get("handoff")
    if not isinstance(proof, dict) or proof.get("nonce") != prepared.get("handoff_nonce") or \
       proof.get("pending") != 0 or proof.get("pass") != 1 or proof.get("generation") != 2 or \
       proof.get("from") != a.get("elf_sha256") or proof.get("to") != b.get("elf_sha256"):
        return False
    before, after = proof.get("before"), proof.get("after")
    if before != prepared.get("prepared_snapshot") or not isinstance(after, dict):
        return False
    cookie = before.get("cookie")
    fields = ("magic", "cookie", "entries", "samples", "rtc_ticks", "max_rtc_gap",
              "pin_faults", "stack_faults", "hcp_enabled")
    if any(type(s.get(k)) is not int or not 0 <= s[k] <= 0xffffffff for s in (before, after) for k in fields):
        return False
    limit = row.get("gap_limit", 0)
    return bool(cookie) and 0 < limit <= 272 and all(
        s["magic"] == 0x554c5031 and s["cookie"] == cookie and s["entries"] == 1 and
        s["pin_faults"] == s["stack_faults"] == s["hcp_enabled"] == 0 and
        0 < s["max_rtc_gap"] <= limit for s in (before, after)) and \
        before["max_rtc_gap"] <= after["max_rtc_gap"] <= row.get("max_rtc_gap", 0) <= limit and \
        20 < ((after["samples"] - before["samples"]) & 0xffffffff) < 1000000 and \
        0 < ((after["rtc_ticks"] - before["rtc_ticks"]) & 0xffffffff) < 180 * 136000 and \
        row.get("cookie") == cookie and row.get("entries") == 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--from-artifact", required=True, type=Path)
    parser.add_argument("--to-artifact", required=True, type=Path)
    parser.add_argument("--source-evidence", type=Path)
    parser.add_argument("--read-prepared", type=Path, help="read B's retained result; sends status only")
    parser.add_argument("--port", required=True)
    parser.add_argument("--mac", required=True)
    parser.add_argument("--e4-off", action="store_true", required=True)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    if bool(args.source_evidence) == bool(args.read_prepared):
        parser.error("choose one of --source-evidence or --read-prepared")
    if args.output.exists() or not re.fullmatch(r"(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}", args.mac):
        parser.error("new evidence path and explicit physical MAC required")
    a, b = verified_bundle(args.from_artifact), verified_bundle(args.to_artifact)
    if not compatible(a, b):
        parser.error("A/B ownership contracts do not match")
    source_path = args.source_evidence or args.read_prepared
    source = json.loads(source_path.read_text())
    if source.get("mac") != args.mac.upper():
        parser.error("evidence belongs to a different board")
    if args.source_evidence:
        if source.get("artifact") != a or source.get("survival_pass") is not True or \
           not runner.survival_receipts(source.get("rows", []), a, args.mac, source.get("trial_nonce")):
            parser.error("A's five sealed restart records are required")
    elif source.get("prepared") is not True or source.get("from_artifact") != a or source.get("to_artifact") != b:
        parser.error("prepared ticket does not match the exact A/B artifacts")
    import serial
    from serial.tools import list_ports
    ports = [p for p in list_ports.comports() if p.device == args.port]
    if len(ports) != 1 or (ports[0].serial_number or "").upper() != args.mac.upper() or \
       (ports[0].vid, ports[0].pid) != (0x303a, 0x1001):
        raise SystemExit("Physical USB identity mismatch; no port opened")
    report = dict(schema=1, mac=args.mac.upper(), from_artifact=a, to_artifact=b, prepared=False,
                  handoff_pass=False, ota_enabled=False, ota_validated=False,
                  scope="offline_usb_e4_off_only", rows=[],
                  source_evidence_sha256=hashlib.sha256(source_path.read_bytes()).hexdigest())
    nonce = source.get("handoff_nonce") if args.read_prepared else secrets.randbits(32) | 1
    report["handoff_nonce"] = nonce
    usb = serial.Serial(port=None, baudrate=115200, timeout=0.2, exclusive=True)
    usb.dtr = usb.rts = False
    usb.port = args.port
    expected = b if args.read_prepared else a
    def save():
        args.output.write_text(json.dumps(report, indent=2) + "\n")
    try:
        usb.open()
        def receive(deadline):
            while time.monotonic() < deadline:
                line = usb.readline().decode(errors="replace")
                at = line.find("ULP_POC {")
                if at < 0:
                    continue
                try:
                    row = json.loads(line[at + 8:])
                except ValueError:
                    continue
                if not runner.identity(row, expected, args.mac) or row.get("hcp_enabled") != 0:
                    report["rejected_report"] = row
                    raise RuntimeError("Live ownership/firmware identity mismatch")
                report["rows"].append(row)
                save()
                return row
            raise TimeoutError("No handoff report; no recovery or retry")
        initial = receive(time.monotonic() + 15)
        if args.read_prepared:
            usb.write(b"status\n")
            deadline = time.monotonic() + 5
            while True:
                row = receive(deadline)
                if row.get("event") == "status":
                    break
            report["handoff_pass"] = handoff_result(row, source, a, b, args.mac)
            if not report["handoff_pass"]:
                raise RuntimeError("Offline A->B handoff continuity failed")
        else:
            if initial.get("trial_nonce") != source["trial_nonce"] or initial.get("phase") != 2 or \
               initial.get("completed") != 5 or initial.get("failures") != 0 or \
               initial.get("cookie") != source["rows"][-1].get("cookie"):
                raise RuntimeError("Live A proof differs from the sealed source trial")
            usb.write(("handoff %08x %s\n" % (nonce, b["elf_sha256"])).encode())
            deadline = time.monotonic() + 5
            while True:
                row = receive(deadline)
                if row.get("event") == "command_rejected":
                    raise RuntimeError("Handoff refused")
                if row.get("event") == "handoff_prepared":
                    break
            proof = row.get("handoff", {})
            if proof.get("nonce") != nonce or proof.get("pending") != 1 or \
               proof.get("from") != a["elf_sha256"] or proof.get("to") != b["elf_sha256"]:
                raise RuntimeError("Prepared ticket target mismatch")
            report["prepared_snapshot"] = proof["before"]
            report["prepared"] = True
        save()
        print("Offline handoff evidence saved; product OTA remains locked.")
    except BaseException as exc:
        report["failure"] = type(exc).__name__ + ": " + str(exc)
        save()
        raise
    finally:
        usb.close()


if __name__ == "__main__":
    main()
