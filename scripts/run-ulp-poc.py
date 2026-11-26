#!/usr/bin/env python3
"""Identity-bound USB PoC runner. Optional isolated scratch writes; no OTA or motor commands."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import secrets
import time

ERROR_FIELDS = ("pin_faults", "stack_faults", "crc_errors", "malformed", "overflows",
                "parity_errors", "framing_errors", "timing_errors", "rx_timing_errors", "tx_timing_errors",
                "unsupported_frames")
STARTUP_ENVELOPE = re.compile(rb"\x02[0-9A-F]{8}\x03\x0a")


def modbus_residue(data):
    crc = 0xffff
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0xa001 if crc & 1 else 0)
    return crc


def startup_trace(row):
    """Check captured framing/timing, without claiming unknown startup integrity."""
    try:
        data = bytes.fromhex(row.get("first_startup_hex", ""))
    except (TypeError, ValueError):
        return False
    if not 12 <= len(data) <= 256 or not STARTUP_ENVELOPE.fullmatch(data[:11]) or \
       any(byte != 1 for byte in data[11:]) or \
       type(row.get("first_startup_modbus_residue")) is not int or \
       row["first_startup_modbus_residue"] != modbus_residue(data):
        return False
    t = row.get("first_startup_rx")
    if not isinstance(t, dict) or any(type(t.get(k)) is not int or not 0 <= t[k] <= 0xffffffff
                                      for k in ("bytes", "captured", "frame_index", "rtu_before",
                                                "bit_cycles", "gap_cycles", "classified_cycle")):
        return False
    bit, gap = t["bit_cycles"], t["gap_cycles"]
    if t["bytes"] != len(data) or t["captured"] != min(len(data), 32) or \
       t["frame_index"] != 1 or t["rtu_before"] != 0 or not 200 <= bit <= 500 or \
       row.get("bit_cycles") != bit or not 11 * bit < gap < 200 * bit:
        return False
    starts = t.get("starts")
    if not isinstance(starts, list) or len(starts) != t["captured"] or \
       any(type(v) is not int or not 0 <= v <= 0xffffffff for v in starts) or \
       any(not 0 < ((b - a) & 0xffffffff) < 11 * bit + gap for a, b in zip(starts, starts[1:])):
        return False
    if t["captured"] == len(data):
        idle = (t["classified_cycle"] - starts[-1] - 11 * bit) & 0xffffffff
        if not gap <= idle <= gap + bit:
            return False
    return True


def firmware_identity(row, manifest, mac):
    return (row.get("schema") == 1 and row.get("board") == "atoms3_lite_a131" and
            row.get("mac", "").upper() == mac.upper() and row.get("elf") == manifest["elf_sha256"] and
            row.get("ota_enabled") is False and
            (manifest.get("owner_schema") != 2 or
             (row.get("owner_schema") == 2 and row.get("generation") == manifest.get("generation") and
              row.get("contract") == manifest.get("owner_contract_sha256"))))


def identity(row, manifest, mac):
    return (firmware_identity(row, manifest, mac) and row.get("snapshot_ok") is True and
            (manifest.get("owner_schema") != 2 or row.get("owner_ready") is True))


def survival(rows, manifest, mac):
    passes = [r for r in rows if r.get("event") == "restart_pass"]
    if len(passes) != 5 or [r.get("completed") for r in passes] != [1, 2, 3, 4, 5]:
        return False
    if any(r.get("event") in {"restart_fail", "failed", "snapshot_failed"} for r in rows):
        return False
    cookie = passes[0].get("cookie")
    return bool(cookie) and all(identity(r, manifest, mac) and r.get("cookie") == cookie and
                               r.get("reset_reason") == 3 and r.get("entries") == 1 and
                               r.get("failures") == 0 and r.get("pin_faults") == 0 and
                               r.get("stack_faults") == 0 and r.get("hcp_enabled") == 0 and
                               0 < r.get("gap_limit", 0) and 0 < r.get("max_rtc_gap", 0) <= r["gap_limit"]
                               for r in passes)


def survival_receipts(rows, manifest, mac, nonce):
    """All five sealed before/after records are mandatory, even after USB recovery."""
    if type(nonce) is not int or not 0 < nonce <= 0xffffffff:
        return False
    if any(r.get("event") in {"restart_fail", "failed", "snapshot_failed", "proof_invalid"} for r in rows):
        return False
    collected = {}
    last = None
    cookie = None
    fields = ("magic", "cookie", "entries", "samples", "rtc_ticks", "max_rtc_gap",
              "pin_faults", "stack_faults", "hcp_enabled")
    for row in rows:
        receipt = row.get("restart_receipt")
        if receipt is None:
            continue
        if not identity(row, manifest, mac) or row.get("restart_receipt_schema") != 1 or \
           row.get("trial_nonce") != nonce or row.get("receipt_sealed") is not True or \
           not isinstance(receipt, dict) or receipt.get("nonce") != nonce or \
           any(type(receipt.get(k)) is not int for k in ("nonce", "index", "reset_reason", "pass")) or \
           type(receipt.get("index")) is not int or not 1 <= receipt["index"] <= 5 or \
           receipt.get("reset_reason") != 3 or receipt.get("pass") != 1:
            return False
        before, after = receipt.get("before"), receipt.get("after")
        if any(not isinstance(s, dict) or any(type(s.get(k)) is not int or not 0 <= s[k] <= 0xffffffff
                                              for k in fields) for s in (before, after)):
            return False
        if cookie is None:
            cookie = before["cookie"]
        limit = row.get("gap_limit", 0)
        if not cookie or type(limit) is not int or not 0 < limit <= 272 or \
           any(s["magic"] != 0x554c5031 or s["cookie"] != cookie or s["entries"] != 1 or
               s["pin_faults"] or s["stack_faults"] or s["hcp_enabled"] or
               not 0 < s["max_rtc_gap"] <= limit for s in (before, after)) or \
           not 20 < ((after["samples"]-before["samples"]) & 0xffffffff) < 1000000 or \
           not 0 < ((after["rtc_ticks"]-before["rtc_ticks"]) & 0xffffffff) < 2000000 or \
           after["max_rtc_gap"] < before["max_rtc_gap"]:
            return False
        index = receipt["index"]
        if index in collected and collected[index] != receipt:
            return False
        collected[index] = receipt
        last = row
    if sorted(collected) != [1,2,3,4,5] or last is None:
        return False
    for index in range(2,6):
        a, b = collected[index-1]["after"], collected[index]["before"]
        if not 0 < ((b["samples"]-a["samples"]) & 0xffffffff) < 1000000 or \
           not 0 < ((b["rtc_ticks"]-a["rtc_ticks"]) & 0xffffffff) < 2000000 or \
           b["max_rtc_gap"] < a["max_rtc_gap"]:
            return False
    current = rows[-1]
    return (identity(current, manifest, mac) and current.get("trial_nonce") == nonce and
            current.get("cookie") == cookie and current.get("entries") == 1 and
            current.get("failures") == 0 and current.get("completed") == 5 and
            current.get("hcp_enabled") == 0 and current.get("pin_faults") == 0 and
            current.get("stack_faults") == 0 and
            collected[5]["after"]["max_rtc_gap"] <= current.get("max_rtc_gap", 0) <= current.get("gap_limit", 0))


def hcp_progress(rows, manifest, mac):
    if len(rows) < 2:
        return False
    first, last = rows[0], rows[-1]
    if any(not identity(r, manifest, mac) or r.get("entries") != 1 or
           r.get("timing_measurement") != "post_io" or
           r.get("hcp_enabled") != 1 or r.get("rx_diag", 0) & 126 or
           any(r.get(k) != 0 for k in ERROR_FIELDS) for r in rows):
        return False
    if len({r.get("cookie") for r in rows}) != 1:
        return False
    if rows[-1].get("rtu_started") != 1 or any(r.get("rtu_started") not in (0, 1) for r in rows):
        return False
    if any(type(r.get("startup_frames")) is not int or r["startup_frames"] not in (0,1) or
           r.get("startup_integrity_verified") is not False or
           (r["startup_frames"] == 1 and not startup_trace(r)) for r in rows):
        return False
    for a, b in zip(rows, rows[1:]):
        if b["rtu_started"] < a["rtu_started"]:
            return False
        if b["startup_frames"] < a["startup_frames"]:
            return False
        if a["rtu_started"] and b.get("startup_frames") != a.get("startup_frames"):
            return False
        if a["startup_frames"] and any(a.get(k) != b.get(k) for k in
                                        ("first_startup_hex", "first_startup_modbus_residue",
                                         "first_startup_rx")):
            return False
    for key in ("samples", "polls", "broadcasts", "replies", "rx_bytes", "status_replies"):
        if any(not isinstance(r.get(key), int) for r in rows):
            return False
        if any(b[key] < a[key] for a, b in zip(rows, rows[1:])):
            return False
    return all(last[k] - first[k] >= 100 for k in ("polls", "broadcasts", "replies", "status_replies"))


def restart_baseline(rows):
    if not rows or rows[-1].get("rtu_started") != 1 or type(rows[-1].get("gap_epoch")) is not int:
        return None
    epoch = rows[-1]["gap_epoch"]
    current = []
    for row in reversed(rows):
        if row.get("gap_epoch") != epoch:
            break
        current.append(row)
    current.reverse()
    if any(type(r.get("status_replies")) is not int or
           type(r.get("hcp_max_gap_ticks")) is not int for r in current):
        return None
    if current[-1]["status_replies"] - current[0]["status_replies"] < 100:
        return None
    gap = max(r["hcp_max_gap_ticks"] for r in current)
    return (epoch, gap) if gap > 0 else None


def hcp_restart(before, after, manifest, mac):
    baseline = restart_baseline(before)
    if not baseline or not hcp_progress(before + after, manifest, mac) or not hcp_progress(after, manifest, mac):
        return False
    epoch, gap = baseline
    # Reject a newly extended bus gap, even if traffic resumes and counters grow.
    limit = gap + max(gap // 2, before[-1].get("gap_limit", 0))
    return (all(r.get("gap_epoch") == epoch and r.get("rtu_started") == 1 and
                r.get("startup_frames") == before[-1].get("startup_frames") for r in after) and
            any(r.get("event") == "hcp_rebooting" for r in after) and
            any(r.get("event") == "boot" and r.get("reset_reason") == 3 for r in after) and
            all(0 < r.get("hcp_max_gap_ticks", 0) <= limit for r in after))


def scratch_continuity(before, after, manifest, mac, nonce):
    baseline = restart_baseline(before)
    if not baseline or not hcp_progress(before + after, manifest, mac) or not hcp_progress(after, manifest, mac):
        return False
    epoch, gap = baseline
    limit = gap + max(gap // 2, before[-1].get("gap_limit", 0))
    if any(r.get("event") in {"boot", "scratch_fail", "scratch_interrupted", "owner_blocked"} or
           r.get("gap_epoch") != epoch or not 0 < r.get("hcp_max_gap_ticks", 0) <= limit for r in after):
        return False
    if [r.get("event") for r in after if r.get("event") in
            {"scratch_prepared", "scratch_started", "scratch_pass"}] != \
            ["scratch_prepared", "scratch_started", "scratch_pass"]:
        return False
    total = 0x80000 * 8
    previous = dict(written=0, verified=0, erased=0, state=1)
    for row in after:
        p = row.get("scratch")
        if not isinstance(p, dict) or p.get("nonce") != nonce or \
           any(type(p.get(k)) is not int or not previous[k] <= p[k] <= total
               for k in ("written", "verified", "erased")) or \
           type(p.get("state")) is not int or not previous["state"] <= p["state"] <= 3 or \
           p["verified"] > p["written"] or p["erased"] > p["verified"]:
            return False
        previous = p
    return bool(after) and after[-1].get("event") == "scratch_pass" and \
        all(previous[k] == total for k in ("written", "verified", "erased")) and \
        previous.get("state") == 3 and previous.get("restored") == 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True)
    parser.add_argument("--mac", required=True, help="physically confirmed AtomS3 Lite + A131 MAC")
    parser.add_argument("--artifact", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--mode", choices=("survival", "hcp"), default="survival")
    parser.add_argument("--hcp-restart", action="store_true")
    parser.add_argument("--initialize-owner", action="store_true",
                        help="explicitly initialize the new owner ABI once; E4 must be off")
    parser.add_argument("--e4-off", action="store_true", help="physical E4-off confirmation")
    parser.add_argument("--scratch-stress", action="store_true",
                        help="4 MiB verified writes/erases in the empty unpartitioned tail only")
    parser.add_argument("--resume-proof-from", type=Path,
                        help="read stored receipts for the same trial; never send survive or reset")
    args = parser.parse_args()
    if args.hcp_restart and args.mode != "hcp":
        parser.error("--hcp-restart requires --mode hcp")
    if args.initialize_owner and (not args.e4_off or args.resume_proof_from):
        parser.error("owner initialization requires --e4-off and a fresh trial")
    if args.scratch_stress and args.mode != "hcp":
        parser.error("--scratch-stress requires --mode hcp")
    if not re.fullmatch(r"(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}", args.mac):
        parser.error("explicit physical MAC required")
    manifest = json.loads(args.artifact.read_text())
    if manifest.get("board") != "atoms3_lite_a131" or manifest.get("ota_enabled") is not False or \
       manifest.get("signature_verified") is not True or manifest.get("restart_receipt_schema") != 1:
        parser.error("not a verified signed AtomS3 Lite/A131 PoC artifact")
    if (args.initialize_owner or args.scratch_stress) and manifest.get("owner_schema") != 2:
        parser.error("new owner ABI is required")
    import serial
    from serial.tools import list_ports
    ports = [p for p in list_ports.comports() if p.device == args.port]
    if len(ports) != 1 or (ports[0].serial_number or "").upper() != args.mac.upper() or \
       (ports[0].vid, ports[0].pid) != (0x303a, 0x1001):
        raise SystemExit("Physical USB identity mismatch; no port opened")
    if args.output.exists():
        raise SystemExit("Refusing to replace existing evidence")
    previous = json.loads(args.resume_proof_from.read_text()) if args.resume_proof_from else None
    resuming = previous is not None
    if resuming and (not isinstance(previous, dict) or previous.get("mac") != args.mac.upper() or
                     previous.get("artifact", {}).get("elf_sha256") != manifest["elf_sha256"] or
                     not isinstance(previous.get("rows"), list) or
                     type(previous.get("trial_nonce")) is not int or
                     not 0 < previous["trial_nonce"] <= 0xffffffff):
        raise SystemExit("Proof source identity/nonce mismatch; no port opened")
    nonce = previous["trial_nonce"] if resuming else secrets.randbits(32) | 1
    rows = list(previous["rows"]) if resuming else []
    report = dict(schema=1, mac=args.mac.upper(), artifact=manifest, survival_pass=False,
                  hcp_pass=False, hcp_restart_pass=False, ota_enabled=False, ota_validated=False,
                  scratch_pass=False, flash_write_continuity_validated=False,
                  scope="known_hcp2_rtu_continuity", startup_integrity_verified=False,
                  startup_policy="first_frame_hex_envelope_soh_train",
                  runner_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
                  trial_nonce=nonce, restart_receipt_schema=1, rows=rows)
    if resuming:
        report.update(source_observation=str(args.resume_proof_from),
                      source_observation_sha256=hashlib.sha256(args.resume_proof_from.read_bytes()).hexdigest(),
                      transport_observation_failure=previous.get("failure"), proof_readout_only=True)

    def save():
        args.output.write_text(json.dumps(report, indent=2) + "\n")

    usb = serial.Serial(port=None, baudrate=115200, timeout=0.2, exclusive=True)
    usb.dtr = usb.rts = False
    usb.port = args.port
    usb.open()
    save()
    try:
        def receive(deadline, uninitialized=False):
            while time.monotonic() < deadline:
                line = usb.readline().decode(errors="replace")
                at = line.find("ULP_POC {")
                if at < 0:
                    continue
                try:
                    row = json.loads(line[at + 8:])
                except ValueError:
                    continue
                accepted = identity(row, manifest, args.mac)
                if uninitialized:
                    accepted = firmware_identity(row, manifest, args.mac)
                if not accepted:
                    report["rejected_report"] = row
                    raise RuntimeError("Firmware/report identity or snapshot mismatch")
                rows.append(row)
                save()
                return row
            raise TimeoutError("PoC report deadline; no automatic retry")

        initial=receive(time.monotonic() + 15, uninitialized=args.initialize_owner)
        if args.initialize_owner:
            if initial.get("owner_ready") is True:
                raise RuntimeError("Owner already initialized; no reinitialization permitted")
            usb.reset_input_buffer()
            usb.write(("init %08x E4_OFF\n" % nonce).encode())
            deadline = time.monotonic() + 10
            while True:
                initialized = receive(deadline, uninitialized=True)
                if initialized.get("event") in {"owner_blocked", "command_rejected"}:
                    raise RuntimeError("Owner initialization refused or invalid")
                if initialized.get("event") == "owner_initialized":
                    if not identity(initialized, manifest, args.mac):
                        raise RuntimeError("Initialized owner does not match the signed contract")
                    break
        if initial.get("phase")==1:
            raise RuntimeError("A restart test is already running; refusing a concurrent test")
        usb.reset_input_buffer()
        if resuming:
            if initial.get("trial_nonce") != nonce or initial.get("hcp_enabled") != 0:
                raise RuntimeError("Stored proof does not belong to the isolated requested trial")
            usb.write(b"proof\n")
        else:
            usb.write(("survive %08x\n" % nonce).encode())
        deadline = time.monotonic() + (15 if resuming else 90)
        while True:
            row = receive(deadline)
            if row["event"] in ("restart_fail", "failed"):
                raise RuntimeError("ULP restart continuity failed; HCP remains disabled")
            if row["event"] == ("proof_end" if resuming else "survival_pass"):
                break
        if not resuming:
            usb.write(b"proof\n")
            readout_deadline = time.monotonic()+10
            while receive(readout_deadline).get("event") != "proof_end":
                pass
        report["survival_pass"] = survival_receipts(rows, manifest, args.mac, nonce)
        save()
        if not report["survival_pass"]:
            raise RuntimeError("Incomplete or invalid five-restart evidence")
        print("Five planned restarts passed; this is not an OTA acceptance.", flush=True)
        if args.mode == "survival":
            return
        print("Keep E4 off. Use one power source only: USB powers Atom/A131; isolate A131 V+.\n"
              "Only confirmed HCP A/B/GND may connect to E4. No other accessory at address 2.\n"
              "Do not connect full HCP bus power and USB together.", flush=True)
        if input("After verifying the isolated bench wiring, type ARM: ").strip() != "ARM":
            raise RuntimeError("HCP test not armed")
        usb.write(b"hcp\n")
        arm_deadline=time.monotonic()+5
        while receive(arm_deadline).get("hcp_enabled") != 1:
            pass
        input("ULP HCP listener ready. Switch E4 on, then press Enter: ")
        def observe(seconds):
            seen = []; end = time.monotonic() + seconds
            while time.monotonic() < end:
                seen.append(receive(end + 2))
            return seen
        hcp_rows = observe(35)
        if not hcp_progress(hcp_rows, manifest, args.mac):
            raise RuntimeError("HCP UART/protocol proof failed; no reboot attempted")
        if args.hcp_restart:
            if restart_baseline(hcp_rows) is None:
                raise RuntimeError("No stable post-scan status baseline; no reboot attempted")
            restart_at=len(rows)
            usb.write(b"reboot\n")
            observe(35)
            restarted=rows[restart_at:]
            if not hcp_restart(hcp_rows, restarted, manifest, args.mac):
                raise RuntimeError("HCP continuity over restart failed")
            report["hcp_restart_pass"]=True
            hcp_rows = restarted
        if args.scratch_stress:
            if restart_baseline(hcp_rows) is None:
                raise RuntimeError("No stable scratch baseline; no flash write attempted")
            scratch_at = len(rows)
            scratch_nonce = secrets.randbits(32) | 1
            report["scratch_nonce"] = scratch_nonce
            usb.write(("scratch_prepare %08x\n" % scratch_nonce).encode())
            deadline = time.monotonic() + 5
            while receive(deadline).get("event") != "scratch_prepared":
                pass
            observe(35)
            if not hcp_progress(rows[scratch_at:], manifest, args.mac):
                raise RuntimeError("Scratch preparation stalled; no write attempted")
            usb.write(("scratch %08x\n" % scratch_nonce).encode())
            deadline = time.monotonic() + 300
            while True:
                event = receive(deadline).get("event")
                if event in {"scratch_fail", "scratch_interrupted", "command_rejected"}:
                    raise RuntimeError("Flash stress refused or failed; no retry")
                if event == "scratch_pass":
                    break
            report["scratch_pass"] = scratch_continuity(hcp_rows, rows[scratch_at:], manifest,
                                                       args.mac, scratch_nonce)
            report["flash_write_continuity_validated"] = report["scratch_pass"]
            if not report["scratch_pass"]:
                raise RuntimeError("Flash/HCP continuity evidence failed")
        report["hcp_pass"] = True
        save()
        print("HCP neutral traffic passed; OTA remains unvalidated and disabled.", flush=True)
    except BaseException as exc:
        report["failure"] = type(exc).__name__ + ": " + str(exc)
        save()
        raise
    finally:
        usb.close()


if __name__ == "__main__":
    main()
