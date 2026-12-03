#!/usr/bin/env python3
"""Run and confirm authorized ULP kernel migration trials over the local network."""

from __future__ import annotations

import argparse
import http.client
import json
import math
import re
import secrets
import sys
import time
from urllib.parse import urlsplit

PHASE_NAMES = {
    0: 'empty',
    1: 'preparing',
    2: 'keeper',
    3: 'installed',
    4: 'observing',
    5: 'passed',
    6: 'failed',
}
NONCE_RE = re.compile(r'[0-9a-f]{8}\Z')
TOKEN_RE = re.compile(r'[0-9a-f]{32}\Z')
DRIVE_CONFIRMATION = 'NORMAL_NO_07'
TRANSIENT = (OSError, http.client.HTTPException)
LOST_RESPONSE = (*TRANSIENT, json.JSONDecodeError)


class MigrationError(Exception):
    pass


class Device:
    def __init__(self, origin: str, connect_host: str | None = None):
        address = urlsplit(origin)
        if (address.scheme != 'http' or not address.hostname or address.username or
                address.password or address.path not in ('', '/') or address.query or
                address.fragment):
            raise MigrationError('Use a local HTTP origin such as http://192.0.2.10')
        if connect_host is not None and not connect_host.strip():
            raise MigrationError('Connect host cannot be empty')
        self.netloc = address.netloc
        self.origin = f'http://{address.netloc}'
        self.host = connect_host.strip() if connect_host is not None else address.hostname
        self.port = address.port
        self.override_host = self.host != address.hostname

    def request(self, route: str, body: bytes | None = None, headers: dict[str, str] | None = None,
                timeout: float = 5, expect_json: bool = False):
        req_headers = dict(headers) if headers else {}
        if self.override_host:
            req_headers['Host'] = self.netloc
        connection = http.client.HTTPConnection(self.host, self.port, timeout=timeout)
        try:
            connection.request('GET' if body is None else 'POST', route, body, req_headers)
            response = connection.getresponse()
            raw = response.read(65537)
            if len(raw) > 65536:
                raise MigrationError(f'{route}: response is too large')
            content_type = (response.getheader('Content-Type') or '').split(';', 1)[0].strip().lower()
            if expect_json:
                parsed = json.loads(raw)
                if not isinstance(parsed, dict):
                    raise MigrationError(f'{route}: expected JSON object response')
                return response.status, parsed
            if content_type == 'application/json' or (not content_type and raw.lstrip().startswith(b'{')):
                parsed = json.loads(raw)
                if isinstance(parsed, dict):
                    return response.status, parsed
            return response.status, {'message': raw.decode('utf-8', 'replace').strip()}
        finally:
            connection.close()

    def get(self, route: str):
        status, value = self.request(route, expect_json=True)
        if status != 200:
            raise MigrationError(f'{route}: HTTP {status}')
        return value

    def post(self, route: str, headers: dict[str, str], payload: bytes = b'', timeout: float = 10):
        token = self.get('/session')['token']
        if not isinstance(token, str) or not TOKEN_RE.fullmatch(token):
            raise MigrationError('Device did not provide an update token')
        req_headers = {**headers, 'Origin': self.origin, 'X-Setup-Token': token}
        return self.request(route, payload, req_headers, timeout)


def fresh_nonce(prior_nonce: int = 0) -> int:
    while True:
        candidate = secrets.randbelow(0xffffffff) + 1
        if candidate != prior_nonce:
            return candidate


def parse_nonce(raw: str) -> int:
    if not isinstance(raw, str) or not NONCE_RE.fullmatch(raw):
        raise MigrationError('Nonce must be a nonzero 8-character lowercase hex value')
    value = int(raw, 16)
    if value == 0:
        raise MigrationError('Nonce must be a nonzero 8-character lowercase hex value')
    return value


def format_nonce(value: int) -> str:
    return f'{value & 0xffffffff:08x}'


def wait_for_receipt(device: Device, ticket: int, timeout: float, interval: float = 0.5) -> dict:
    until = time.monotonic() + timeout
    while True:
        try:
            report = device.get('/debug/ulp/migration')
        except LOST_RESPONSE:
            pass
        else:
            if report.get('nonce') == ticket and report.get('phase') in (5, 6):
                return report
        remaining = until - time.monotonic()
        if remaining <= 0:
            break
        time.sleep(min(interval, remaining))
    raise MigrationError(f'Migration trial {format_nonce(ticket)} did not finish within {timeout:g}s')


def read_status(device: Device) -> dict:
    return device.get('/debug/ulp/migration')


def run_trial(device: Device, action: str, timeout: float) -> dict:
    if action not in ('same', 'candidate'):
        raise MigrationError(f'Unsupported trial action: {action}')
    prior = device.get('/debug/ulp/migration')
    if action == 'candidate':
        src_sha = prior.get('source_sha256')
        if (prior.get('phase') != 5 or prior.get('error') != 0 or
                prior.get('owner_confirmed') is not True or
                not isinstance(src_sha, str) or not src_sha or
                src_sha != prior.get('target_sha256')):
            raise MigrationError('Confirmed same-kernel trial is required before candidate handoff')
    ticket = fresh_nonce(int(prior.get('nonce') or 0))
    nonce_hex = format_nonce(ticket)
    try:
        status, result = device.post('/debug/ulp/migration', {
            'X-ULP-Mode': 'development',
            'X-ULP-Action': action,
            'X-ULP-Nonce': nonce_hex,
        })
    except LOST_RESPONSE:
        print(
            f'/debug/ulp/migration: response lost; polling receipt for {nonce_hex} without retrying',
            file=sys.stderr,
            flush=True,
        )
    else:
        if status != 202:
            message = result.get('message', 'rejected') if isinstance(result, dict) else 'rejected'
            raise MigrationError(f'/debug/ulp/migration: HTTP {status}, {message}')
    return wait_for_receipt(device, ticket, timeout)


def submit_confirmation(device: Device, action: str, nonce_hex: str,
                        confirm_drive: str) -> tuple[dict, dict]:
    if action not in ('confirm', 'recover'):
        raise MigrationError(f'Unsupported confirmation action: {action}')
    ticket = parse_nonce(nonce_hex)
    if confirm_drive != DRIVE_CONFIRMATION:
        raise MigrationError(
            f'Explicit --confirm-drive {DRIVE_CONFIRMATION} is required after inspecting the drive display'
        )
    headers = {
        'X-ULP-Mode': 'development',
        'X-ULP-Action': action,
        'X-ULP-Nonce': nonce_hex,
        'X-Confirm-Drive': confirm_drive,
    }
    try:
        status, result = device.post('/debug/ulp/migration', headers)
    except LOST_RESPONSE as exc:
        receipt = device.get('/debug/ulp/migration')
        if action == 'confirm':
            recorded = (
                receipt.get('nonce') == ticket
                and receipt.get('phase') == 5
                and receipt.get('error') == 0
                and receipt.get('owner_confirmed') is True
            )
        else:
            recorded = (
                receipt.get('nonce') == ticket
                and receipt.get('phase') == 6
                and receipt.get('restored') is True
                and receipt.get('owner_confirmed') is True
            )
        if recorded:
            return {'message': f'{action} verified from receipt after lost response'}, receipt
        raise MigrationError(f'/debug/ulp/migration: response lost and {action} was not recorded') from exc
    if status != 200:
        message = result.get('message', 'rejected') if isinstance(result, dict) else 'rejected'
        raise MigrationError(f'/debug/ulp/migration: HTTP {status}, {message}')
    receipt = device.get('/debug/ulp/migration')
    return result, receipt


def annotate_receipt(receipt: dict) -> dict:
    annotated = dict(receipt)
    phase = receipt.get('phase')
    if isinstance(phase, int):
        annotated['phase_name'] = PHASE_NAMES.get(phase, f'unknown({phase})')
    nonce_val = receipt.get('nonce')
    if isinstance(nonce_val, int):
        annotated['nonce_hex'] = format_nonce(nonce_val)
    return annotated


def validate_args(args: argparse.Namespace) -> None:
    if not math.isfinite(args.timeout) or args.timeout <= 0:
        raise MigrationError('--timeout must be positive')
    if args.action in ('status', 'same', 'candidate'):
        if args.nonce is not None:
            raise MigrationError(f'--nonce is only valid with confirm or recover, not {args.action}')
        if args.confirm_drive is not None:
            raise MigrationError(
                f'--confirm-drive is only valid with confirm or recover, not {args.action}'
            )
        return
    if not args.nonce:
        raise MigrationError(f'--nonce is required for {args.action}')
    parse_nonce(args.nonce)
    if args.confirm_drive != DRIVE_CONFIRMATION:
        raise MigrationError(
            f'Explicit --confirm-drive {DRIVE_CONFIRMATION} is required after inspecting the drive display'
        )


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('device', help='local HTTP origin, e.g. http://supramatic-hcp-esp32.local')
    parser.add_argument('action', choices=('status', 'same', 'candidate', 'confirm', 'recover'),
                        help='migration inspection, handoff trial, or drive-confirmed action')
    parser.add_argument('--connect', help='optional TCP host or IP override preserving Origin/Host headers')
    parser.add_argument('--nonce', help='8-character lowercase hex nonce for confirm or recover')
    parser.add_argument('--confirm-drive', help=f'must be {DRIVE_CONFIRMATION} for confirm or recover')
    parser.add_argument('--timeout', type=float, default=30.0,
                        help='trial polling timeout in seconds (default: 30)')
    parser.add_argument('--json', action='store_true', help='print raw receipt JSON only')
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        validate_args(args)
        device = Device(args.device, connect_host=args.connect)
        if args.action == 'status':
            receipt = read_status(device)
            print(json.dumps(receipt if args.json else annotate_receipt(receipt), indent=2))
            return 0
        if args.action in ('same', 'candidate'):
            receipt = run_trial(device, args.action, args.timeout)
            passed = receipt.get('phase') == 5 and receipt.get('error') == 0
            print(json.dumps(receipt if args.json else annotate_receipt(receipt), indent=2))
            if not args.json:
                nonce_hex = format_nonce(int(receipt.get('nonce') or 0))
                next_action = 'confirm' if passed else 'recover'
                state_word = 'PASSED' if passed else 'FAILED'
                print(
                    f'Trial {state_word} (nonce={nonce_hex}). Inspect the drive display for normal '
                    f'operation before running: python3 scripts/ulp-migration.py {device.origin} '
                    f'{next_action} --nonce {nonce_hex} --confirm-drive {DRIVE_CONFIRMATION}',
                    flush=True,
                )
            return 0 if passed else 1
        result, receipt = submit_confirmation(device, args.action, args.nonce, args.confirm_drive)
        print(json.dumps(receipt if args.json else annotate_receipt(receipt), indent=2))
        if not args.json and isinstance(result, dict) and result.get('message'):
            print(result['message'], flush=True)
        return 0
    except (MigrationError, OSError, ValueError, KeyError, http.client.HTTPException) as error:
        print(f'ULP migration: {error}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
