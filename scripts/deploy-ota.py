#!/usr/bin/env python3
"""Qualify, deploy and verify a signed ULP firmware bundle over the local network."""
import argparse
from dataclasses import dataclass
import hashlib
import http.client
import json
from pathlib import Path
import re
import runpy
import secrets
import subprocess
import sys
import time
from urllib.parse import urlsplit

ROOT = Path(__file__).resolve().parents[1]
VERSIONS = runpy.run_path(str(Path(__file__).with_name('ota_version.py')))
parse_version = VERSIONS['parse_version']
image_info = runpy.run_path(str(Path(__file__).with_name('ota-artifact.py')))['image_info']
DIGEST = re.compile(r'[0-9a-f]{64}\Z')
TRANSIENT = (OSError, http.client.HTTPException)
LOST_RESPONSE = (*TRANSIENT, json.JSONDecodeError)


class DeploymentError(Exception):
    pass


@dataclass(frozen=True)
class Bundle:
    manifest: dict
    payload: bytes

    @classmethod
    def load(cls, directory):
        raw = (directory / 'ota-artifact.json').read_bytes()
        if len(raw) > 65536:
            raise DeploymentError('Oversized bundle index')
        verified = subprocess.run(
            ['openssl', 'dgst', '-sha256', '-verify', str(ROOT / 'security/ota-public-key.txt'),
             '-signature', str(directory / 'ota-artifact.sig'), '-sigopt', 'rsa_padding_mode:pss',
             '-sigopt', 'rsa_pss_saltlen:32', '-sigopt', 'rsa_mgf1_md:sha256'],
            input=raw, capture_output=True, timeout=15)
        if verified.returncode:
            raise DeploymentError('Bundle index signature verification failed')
        manifest = json.loads(raw)
        name = manifest['file']
        if name != VERSIONS['app_filename'](manifest['version']):
            raise DeploymentError('Invalid application filename')
        with (directory / name).open('rb') as firmware:
            payload = firmware.read(0x380001)
        if (manifest['board'] != 'atoms3_lite_a131' or manifest['transport'] != 'ulp' or
                manifest['profile'] != 'homekit_matter' or
                not all(DIGEST.fullmatch(manifest[key]) for key in
                        ('elf_sha256', 'sha256', 'ulp_contract_sha256')) or
                len(payload) != manifest['bytes'] or not 8192 <= len(payload) <= 0x380000 or
                hashlib.sha256(payload).hexdigest() != manifest['sha256'] or
                hashlib.sha256(payload[384:512]).hexdigest() != manifest['ulp_contract_sha256']):
            raise DeploymentError('Application does not match the signed target and payload')
        info = image_info(payload)
        if (any(manifest[key] != info[key] for key in
                ('version', 'elf_sha256', 'board', 'profile', 'transport', 'ulp_contract_sha256')) or
                manifest.get('channel', 'dev') != info['channel']):
            raise DeploymentError('Application does not match the signed target and payload')
        return cls(manifest, payload)

    @property
    def resident_code_sha256(self):
        # The signed 128-byte ULP descriptor contains the immutable-code SHA.
        # The full binary SHA also covers writable memory and differs.
        return self.payload[448:480].hex()


def nonce():
    return secrets.randbelow(0xffffffff) + 1


class Device:
    def __init__(self, origin):
        address = urlsplit(origin)
        if (address.scheme != 'http' or not address.hostname or address.username or
                address.password or address.path not in ('', '/') or address.query or
                address.fragment):
            raise DeploymentError('Use a local HTTP origin such as http://192.0.2.10')
        self.origin = f'http://{address.netloc}'
        self.host, self.port = address.hostname, address.port

    def request(self, route, body=None, headers=None, timeout=5):
        connection = http.client.HTTPConnection(self.host, self.port, timeout=timeout)
        try:
            connection.request('GET' if body is None else 'POST', route, body, headers or {})
            response = connection.getresponse()
            raw = response.read(65537)
            if len(raw) > 65536:
                raise DeploymentError(f'{route}: response is too large')
            return response.status, json.loads(raw)
        finally:
            connection.close()

    def get(self, route):
        status, value = self.request(route)
        if status != 200:
            raise DeploymentError(f'{route}: HTTP {status}')
        return value

    def post(self, route, headers, payload=b'', timeout=8):
        token = self.get('/session')['token']
        if not re.fullmatch(r'[0-9a-f]{32}', token):
            raise DeploymentError('Device did not provide an update token')
        headers = {**headers, 'Origin': self.origin, 'X-Setup-Token': token}
        return self.request(route, payload, headers, timeout)

    def diagnostics(self):
        payload = json.dumps({
            'jsonrpc': '2.0',
            'id': 1,
            'method': 'tools/call',
            'params': {'name': 'get_diagnostics', 'arguments': {}},
        }).encode()
        http, envelope = self.post(
            '/mcp', {'Content-Type': 'application/json', 'Accept': 'application/json'}, payload)
        if http != 200:
            raise DeploymentError(f'/mcp: HTTP {http}')
        if (not isinstance(envelope, dict) or envelope.get('jsonrpc') != '2.0' or
                envelope.get('id') != 1 or 'error' in envelope):
            raise DeploymentError('/mcp: invalid JSON-RPC diagnostics response')
        result = envelope.get('result')
        if not isinstance(result, dict) or result.get('isError') is not False:
            raise DeploymentError('/mcp: diagnostics tool returned an error')
        content = result.get('content')
        if (not isinstance(content, list) or len(content) != 1 or
                not isinstance(content[0], dict) or content[0].get('type') != 'text' or
                not isinstance(content[0].get('text'), str)):
            raise DeploymentError('/mcp: invalid diagnostics tool content')
        try:
            return json.loads(content[0]['text'])
        except json.JSONDecodeError as exc:
            raise DeploymentError('/mcp: invalid diagnostics JSON payload') from exc


def wait_for(read, satisfied, seconds, failure):
    until = time.monotonic() + seconds
    while time.monotonic() < until:
        try:
            sample = read()
        except LOST_RESPONSE:
            pass
        else:
            if satisfied(sample):
                return sample
        time.sleep(2)
    raise DeploymentError(failure)


def command(device, route, header, value):
    ticket = nonce()
    try:
        http, result = device.post(route, {header: value, 'X-ULP-Mode': 'development',
                                          'X-ULP-Nonce': f'{ticket:08x}'})
    except LOST_RESPONSE:
        print(f'{route}: response lost; checking that nonce before proceeding', flush=True)
        return ticket
    if http != 202:
        raise DeploymentError(f'{route}: HTTP {http}, {result.get("message", "rejected")}')
    return ticket


def qualify(device):
    transient = ('update_busy', 'update_health', 'ulp_crc_observation_incomplete')

    def settled(status):
        return (status['busy'] or status['pending_verify'] or
                status.get('update_blocked') not in transient)

    ota = device.get('/ota/status')
    if not settled(ota):
        ota = wait_for(lambda: device.get('/ota/status'), settled, 35,
                       'OTA admission did not stabilize')
    if ota['busy'] or ota['pending_verify']:
        raise DeploymentError('An update or probation is already in progress')
    if ota.get('development_ota'):
        return
    reason = ota.get('update_blocked')
    if reason == 'boot_selection_recovery_required':
        http, result = device.post('/ota/recover', {'X-Confirm-OTA-Recovery': 'RESTORE',
                                                   'X-OTA-Mode': 'development'})
        if http != 200:
            raise DeploymentError(f'Boot selection recovery: HTTP {http}, {result.get("message")}')
        reason = 'ulp_previous_attempt_failed'
    if reason not in ('ulp_evidence_or_live_continuity_missing', 'ulp_previous_attempt_failed'):
        raise DeploymentError(f'Device reports {reason}')
    first = device.get('/debug/ulp')
    if not first['software_reset_observed'] or reason == 'ulp_previous_attempt_failed':
        print('Proving an in-service software restart', flush=True)
        ticket = command(device, '/debug/ulp/restart', 'X-Confirm-ULP-Restart', 'RESTART')
        wait_for(lambda: device.get('/debug/ulp'),
                 lambda d: d['nonce'] == ticket and d['software_reset_observed'],
                 85, 'Same-image restart was not proven')
        ota = wait_for(lambda: device.get('/ota/status'), settled, 35,
                       'OTA admission did not stabilize after restart')
        if ota.get('development_ota') and not ota['busy']:
            return

    def flash_proven(report):
        if report['nonce'] != ticket:
            return False
        return report['state'] in (6, 7)

    flash = device.get('/debug/ulp/flash')
    confirmation = 'RECOVER' if flash.get('recoverable') else 'FLASH'
    for _ in range(2):
        print('Qualifying the bounded scratch region', flush=True)
        ticket = command(device, '/debug/ulp/flash', 'X-Confirm-ULP-Flash', confirmation)
        result = wait_for(lambda: device.get('/debug/ulp/flash'), flash_proven, 320,
                          'Scratch flash proof did not complete')
        if result['state'] == 6 and result['restored'] and not result['error']:
            break
        if not result.get('recoverable') or confirmation == 'RECOVER':
            raise DeploymentError(f'Scratch proof failed with device reason {result["error"]}')
        confirmation = 'RECOVER'
    wait_for(lambda: device.get('/ota/status'),
             lambda d: d.get('development_ota') and not d['busy'], 35,
             'Receiver did not enable OTA after requalification')


def observe_result(device, source, bundle, ticket):
    target = bundle.manifest

    def observed(status):
        if status['busy'] or status['pending_verify']:
            return False
        guard = status.get('hcp_guard', {})
        same_attempt = guard.get('nonce') == ticket
        if same_attempt and guard.get('retryable') and status.get('development_ota'):
            return status['slot'] == source['slot']
        if same_attempt and (status['phase'] in ('confirmed', 'rejected', 'fault') or
                             status.get('update_blocked') == 'ulp_previous_attempt_failed'):
            return True
        return False

    status = wait_for(lambda: device.get('/ota/status'), observed, 155,
                      'Receiver did not confirm this attempt; no automatic retry')
    running_version = status.get('version')
    running_elf = status.get('elf_sha256')
    if not running_version or not running_elf:
        diag = device.diagnostics()
        running_version = running_version or diag['version']
        running_elf = running_elf or diag['elf_sha256']
    if (running_version == target['version'] and running_elf == target['elf_sha256'] and
            status['slot'] != source['slot'] and status['phase'] == 'confirmed' and
            status.get('boot_confirmed', True)):
        return 'confirmed'
    if (status.get('hcp_guard', {}).get('retryable') and status['development_ota'] and
            running_elf == source['elf_sha256'] and status['slot'] == source['slot']):
        return 'retryable'
    raise DeploymentError(f'Update not confirmed. Running {running_version} on {status["slot"]}; '
                          f'{status.get("update_blocked") or status["phase"]}')


def deploy(device, bundle, source):
    qualify(device)
    for attempt in range(2):
        ticket = nonce()
        headers = {'X-Confirm-OTA': 'UPDATE', 'X-OTA-Mode': 'development',
                   'X-OTA-Guard': 'ulp-continuation', 'X-ULP-Nonce': f'{ticket:08x}',
                   'Content-Type': 'application/octet-stream'}
        print(f'Uploading signed {bundle.manifest["version"]}', flush=True)
        try:
            status, result = device.post('/ota', headers, bundle.payload, timeout=330)
        except LOST_RESPONSE:
            print('Upload response lost; checking the receiver before any retry', flush=True)
        else:
            if status != 202:
                after = device.get('/ota/status')
                guard = after.get('hcp_guard', {})
                if not (guard.get('nonce') == ticket and guard.get('retryable')):
                    raise DeploymentError(f'Upload: HTTP {status}, {result.get("message")}')
        if observe_result(device, source, bundle, ticket) == 'confirmed':
            return
        if attempt == 0:
            print('Receiver verified a safe abort; retrying with a new nonce', flush=True)
    raise DeploymentError('Receiver aborted both upload attempts; running firmware is preserved')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('device', help='local HTTP origin')
    parser.add_argument('bundle', type=Path, help='directory containing the signed OTA bundle')
    parser.add_argument('--check', action='store_true', help='validate bundle and read status only')
    args = parser.parse_args()
    try:
        bundle = Bundle.load(args.bundle)
        device = Device(args.device)
        diag = device.diagnostics()
        status = device.get('/ota/status')
        if diag['board'] != bundle.manifest['board']:
            raise DeploymentError('Running board differs from the signed target')
        if diag['elf_sha256'] == bundle.manifest['elf_sha256']:
            boot_confirmed = status.get('boot_confirmed')
            confirmed_phase = (
                (status['phase'] == 'confirmed' and (boot_confirmed is True or boot_confirmed is None)) or
                (status['phase'] == 'ready' and boot_confirmed is True)
            )
            if status['pending_verify'] or not confirmed_phase:
                raise DeploymentError('Target ELF is running but boot confirmation is pending')
            print(f'{diag["version"]} is already running and confirmed')
            return 0
        candidate, candidate_channel = parse_version(bundle.manifest['version'])
        running, running_channel = parse_version(diag['version'])
        if candidate <= running:
            raise DeploymentError('Signed target is not newer than the running version')
        if running_channel == 'stable' and candidate_channel != 'stable':
            raise DeploymentError('Stable firmware requires a stable update')
        if (running_channel == 'dev' and candidate_channel == 'stable' and
                running < parse_version(VERSIONS['BOOTSTRAP_VERSION'])[0]):
            raise DeploymentError(f"Install the {VERSIONS['BOOTSTRAP_VERSION']} OTA bootstrap first")
        if diag['hcp']['transport']['ulp']['code_sha'] != bundle.resident_code_sha256:
            raise DeploymentError('Bundle does not preserve the currently active ULP kernel')
        print(f'{diag["version"]} on {status["slot"]}: '
              f'{status.get("update_blocked") or "OTA ready"}', flush=True)
        if args.check:
            return 0 if status.get('development_ota') else 2
        if running < (0, 7, 49) and diag['hcp']['counters']['crc_errors']:
            raise DeploymentError('Installed firmware requires absolute CRC zero; upload is blocked')
        deploy(device, bundle, {**diag, 'slot': status['slot']})
        print(f'Confirmed {bundle.manifest["version"]} and its signed ELF identity')
    except (DeploymentError, OSError, ValueError, KeyError, http.client.HTTPException,
            subprocess.SubprocessError) as error:
        print(f'OTA: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
