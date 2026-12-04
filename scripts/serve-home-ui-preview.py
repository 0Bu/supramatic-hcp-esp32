#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Serve the firmware UI with an in-memory demo on loopback. No device access."""

import argparse
import json
import math
import time
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from urllib.parse import parse_qs

ROOT = Path(__file__).resolve().parents[1]
UI = ROOT / "main/www/ui.html"
VERSION = ROOT / "version.txt"
TOKEN = "a" * 32


class Demo:
    def __init__(self):
        self.position = 0.0
        self.target = 0.0
        self.updated = time.monotonic()
        self.light = False
        self.door_revision = 0
        self.light_revision = 0
        self.paired = 1
        self.code = "-".join(("135", "79", "246"))
        self.matter = "active"
        self.syslog = ("192.0.2.12", 514)
        self.version = VERSION.read_text(encoding="utf-8").strip()

    def tick(self):
        now = time.monotonic()
        delta = self.target - self.position
        elapsed = now - self.updated
        self.updated = now
        if delta == 0:
            return
        # The demo brakes over the last eight percentage points. This is synthetic
        # motion and never defines the speed or timing of the real drive.
        remaining = abs(delta)
        cruise, braking_distance = 24, 8
        cruise_time = max(0, remaining - braking_distance) / cruise
        if elapsed < cruise_time:
            remaining -= elapsed * cruise
        else:
            acceleration = cruise**2 / (2 * braking_distance)
            stop_time = math.sqrt(2 * min(remaining, braking_distance) / acceleration)
            remaining = 0.5 * acceleration * max(0, stop_time - (elapsed - cruise_time)) ** 2
        self.position = self.target - math.copysign(remaining, delta)

    def status(self):
        self.tick()
        door = (
            "opening"
            if self.position < self.target
            else "closing"
            if self.position > self.target
            else "closed"
            if self.position == 0
            else "open"
            if self.position == 100
            else "stopped"
        )
        return {
            "version": self.version,
            "connected": True,
            "pending": False,
            "storage_error": False,
            "hap_ready": True,
            "paired_controllers": self.paired,
            "bus_seen": True,
            "hcp_ready": True,
            "matter": self.matter,
            "matter_commissioned": self.matter == "active",
            "matter_window_open": self.matter == "commissioning",
            "matter_fabrics": 1 if self.matter == "active" else 0,
            "ip": "192.0.2.10",
            "network": {"associated": True, "rssi": -62, "channel": 6},
            "door": {
                "state": door,
                "position_200": round(self.position * 2),
                "target_position_200": round(self.target * 2) if self.position != self.target else None,
                "light": self.light,
                "light_pending": False,
                "light_target": None,
                "light_revision": str(self.light_revision),
                "error": False,
                "age_ms": 40,
                "command_receipt": None,
            },
        }


class Preview(BaseHTTPRequestHandler):
    def send(self, data, status=200, content_type="application/json"):
        body = json.dumps(data).encode() if isinstance(data, dict) else data
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        demo = self.server.demo
        path = self.path.split("?", 1)[0]
        if path == "/":
            self.send(UI.read_bytes(), content_type="text/html; charset=utf-8")
        elif path in (
            "/door-graffiti.jpg",
            "/door-graffiti-portrait.jpg",
            "/garage-toolbar.png",
            "/garage-workshop.jpg",
            "/garage-workshop-portrait.jpg",
            "/graffiti-wall.jpg",
            "/popup-spray.webp",
            "/pairing-lettering.png",
            "/pairing-spray.png",
            "/popup-config.webp",
            "/popup-actions.webp",
            "/wall-tag.webp",
        ):
            content_type = {
                ".jpg": "image/jpeg",
                ".png": "image/png",
                ".webp": "image/webp",
            }[Path(path).suffix]
            self.send(UI.with_name(path[1:]).read_bytes(), content_type=content_type)
        elif path == "/status":
            self.send(demo.status())
        elif path == "/session":
            self.send({"token": TOKEN})
        elif path == "/pairing" and not demo.paired:
            self.send({"paired": 0, "code": demo.code, "payload": "X-HM:" + "//0023ISYWYABCD"})
        elif path == "/matter/pairing" and demo.matter == "commissioning":
            self.send({"code": "3497-283-9124", "payload": "MT:" + "Y.K9042C00KA0648G00"})
        elif path == "/syslog":
            server, port = demo.syslog
            self.send({"server": server, "port": port, "state": "ready" if server else "disabled"})
        else:
            self.send({"message": "Not found"}, 404)

    def do_POST(self):
        demo = self.server.demo
        demo.tick()
        response = {"ok": True}
        try:
            length = int(self.headers.get("Content-Length", 0))
            if not 0 < length <= 512:
                raise ValueError()
            form = {
                k: v[0]
                for k, v in parse_qs(
                    self.rfile.read(length).decode(), keep_blank_values=True
                ).items()
            }
            if form.get("token") != TOKEN:
                self.send({"message": "Invalid demo session"}, 403)
                return
            if self.path == "/motion":
                cmd = form["command"]
                if cmd == "light":
                    demo.light = not demo.light
                    demo.light_revision += 1
                    response = {"ok": True, "light_revision": str(demo.light_revision)}
                elif cmd in ("light_on", "light_off"):
                    demo.light = cmd == "light_on"
                    demo.light_revision += 1
                    response = {"ok": True, "light_revision": str(demo.light_revision)}
                elif cmd == "stop":
                    demo.target = demo.position
                    demo.door_revision += 1
                    response = {"ok": True, "door_revision": demo.door_revision}
                elif cmd in ("open", "close"):
                    demo.target = 100.0 if cmd == "open" else 0.0
                    demo.door_revision += 1
                    response = {"ok": True, "door_revision": demo.door_revision}
                elif cmd == "position" and demo.position == demo.target:
                    target = int(form["position"])
                    if not 0 <= target <= 100:
                        raise ValueError()
                    demo.target = float(target)
                    demo.door_revision += 1
                    response = {"ok": True, "door_revision": demo.door_revision}
                else:
                    raise ValueError()
            elif self.path == "/unpair" and form.get("confirm") == "UNPAIR":
                demo.paired = 0
            elif self.path == "/pairing-code" and form.get("confirm") == "ROTATE":
                demo.code = "-".join(("246", "80", "135"))
            elif self.path == "/matter/unpair" and form.get("confirm") == "MUNPAIR":
                demo.matter = "closed"
            elif self.path == "/matter/open" and form.get("confirm") == "MOPEN":
                demo.matter = "commissioning"
            elif self.path == "/syslog" and form.get("confirm") == "SYSLOG":
                demo.syslog = (form["server"], int(form["port"]))
            else:
                raise ValueError()
        except (KeyError, ValueError):
            self.send({"message": "Demo command unavailable"}, 400)
            return
        self.send(response)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=8766)
    args = parser.parse_args()
    with HTTPServer(("127.0.0.1", args.port), Preview) as server:
        server.demo = Demo()
        print(f"Local UI preview (simulation): http://127.0.0.1:{server.server_port}/", flush=True)
        server.serve_forever()


if __name__ == "__main__":
    main()
