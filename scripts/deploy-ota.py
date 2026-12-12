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
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from urllib.parse import urlsplit

ROOT = Path(__file__).resolve().parents[1]
VERSIONS = runpy.run_path(str(Path(__file__).with_name('ota_version.py')))
parse_version = VERSIONS['parse_version']
image_info = runpy.run_path(str(Path(__file__).with_name('ota-artifact.py')))['image_info']
ARCHIVE_BASE_URL = 'https://0bu.github.io/supramatic-hcp-esp32/versions'
BASELINE_CACHE = ROOT / '.cache' / 'ota-baseline'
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

    def mcp_call(self, tool_name):
        payload = json.dumps({
            'jsonrpc': '2.0',
            'id': 1,
            'method': 'tools/call',
            'params': {'name': tool_name, 'arguments': {}},
        }).encode()
        http, envelope = self.post(
            '/mcp', {'Content-Type': 'application/json', 'Accept': 'application/json'}, payload)
        if http != 200:
            raise DeploymentError(f'/mcp: HTTP {http}')
        if (not isinstance(envelope, dict) or envelope.get('jsonrpc') != '2.0' or
                envelope.get('id') != 1 or 'error' in envelope):
            raise DeploymentError(f'/mcp ({tool_name}): invalid JSON-RPC diagnostics response')
        result = envelope.get('result')
        if not isinstance(result, dict) or result.get('isError') is not False:
            raise DeploymentError(f'/mcp ({tool_name}): diagnostics tool returned an error')
        content = result.get('content')
        if (not isinstance(content, list) or len(content) != 1 or
                not isinstance(content[0], dict) or content[0].get('type') != 'text' or
                not isinstance(content[0].get('text'), str)):
            raise DeploymentError(f'/mcp ({tool_name}): invalid diagnostics tool content')
        try:
            data = json.loads(content[0]['text'])
        except json.JSONDecodeError as exc:
            raise DeploymentError(f'/mcp ({tool_name}): invalid diagnostics JSON payload') from exc
        if not isinstance(data, dict):
            raise DeploymentError(f'/mcp ({tool_name}): expected a diagnostics object')
        return data

    def diagnostics(self):
        return self.mcp_call('get_diagnostics')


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
    transient = ('update_busy', 'update_health', 'ulp_crc_observation_incomplete',
                 'ulp_bus_quiet_observation_incomplete')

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


def _verify_baseline_identity(bundle, running_version, running_elf, board, ulp_code_sha):
    if (bundle.manifest.get('version') != running_version or
            bundle.manifest.get('elf_sha256') != running_elf or
            bundle.manifest.get('board') != board):
        raise DeploymentError('Baseline bundle does not match the currently running firmware')
    if bundle.resident_code_sha256 != ulp_code_sha:
        raise DeploymentError('Baseline bundle does not match the currently active ULP kernel')


def load_baseline_bundle(running_version, running_elf, board, ulp_code_sha, baseline_dir=None):
    try:
        VERSIONS['public_version'](running_version)
    except ValueError as exc:
        raise DeploymentError('Round-trip baseline requires a running stable release') from exc
    if baseline_dir is not None:
        bundle = Bundle.load(baseline_dir)
        _verify_baseline_identity(bundle, running_version, running_elf, board, ulp_code_sha)
        return bundle
    cache_dir = BASELINE_CACHE / running_version
    bundle = None
    if (cache_dir.is_dir() and not cache_dir.is_symlink() and
            (cache_dir / 'ota-artifact.json').is_file()):
        try:
            cached = Bundle.load(cache_dir)
            _verify_baseline_identity(cached, running_version, running_elf, board, ulp_code_sha)
            bundle = cached
        except (DeploymentError, OSError, ValueError, KeyError, subprocess.SubprocessError):
            bundle = None
    if bundle is None:
        print(f'Fetching verified baseline {running_version} from release archive', flush=True)
        BASELINE_CACHE.mkdir(parents=True, exist_ok=True)
        tmp_dir = Path(tempfile.mkdtemp(prefix=f'{running_version}-', dir=BASELINE_CACHE))
        try:
            app_name = VERSIONS['app_filename'](running_version)
            for name, limit, exact in (('ota-artifact.json', 65536, None),
                                       ('ota-artifact.sig', 384, 384),
                                       (app_name, 0x380000, None)):
                url = f'{ARCHIVE_BASE_URL}/{running_version}/{name}'
                if not url.startswith('https://'):
                    raise DeploymentError('Baseline archive URL must use HTTPS')
                try:
                    with urllib.request.urlopen(url, timeout=30) as resp:
                        if not resp.geturl().startswith('https://'):
                            raise DeploymentError('Baseline archive redirect must use HTTPS')
                        data = resp.read(limit + 1)
                except (urllib.error.URLError, OSError) as exc:
                    raise DeploymentError(
                        f'Could not download baseline {running_version}/{name}: {exc}') from exc
                if len(data) > limit or (exact is not None and len(data) != exact) or not data:
                    raise DeploymentError(f'Invalid baseline archive payload for {name}')
                (tmp_dir / name).write_bytes(data)
            bundle = Bundle.load(tmp_dir)
            _verify_baseline_identity(bundle, running_version, running_elf, board, ulp_code_sha)
            if cache_dir.is_symlink() or cache_dir.is_file():
                cache_dir.unlink()
            elif cache_dir.exists():
                shutil.rmtree(cache_dir)
            tmp_dir.replace(cache_dir)
        finally:
            if tmp_dir.exists():
                shutil.rmtree(tmp_dir, ignore_errors=True)
    return bundle


def stable_check(device, stream_probe=False, timeout=60):
    headers = {'X-OTA-Stream-Probe': '1'} if stream_probe else {}
    label = 'HTTPS stream probe' if stream_probe else 'Stable release check'
    http, result = device.post('/ota/stable/check', headers)
    if http != 202:
        raise DeploymentError(
            f'{label}: HTTP {http}, {result.get("reason") or result.get("message", "rejected")}')
    report = wait_for(
        lambda: device.get('/ota/stable/status'),
        lambda sample: sample.get('state') != 'checking',
        timeout,
        f'{label} did not finish within {timeout}s',
    )
    state = report.get('state')
    reason = report.get('reason') or ''
    if stream_probe:
        if state != 'current' or reason != 'stream_probe_ok':
            raise DeploymentError(f'HTTPS stream probe failed: state={state}, reason={reason or "none"}')
    elif state not in ('current', 'available'):
        raise DeploymentError(f'Stable release check failed: state={state}, reason={reason or "none"}')
    return report


def deploy(device, bundle, source, rollback_previous_slot=False):
    qualify(device)
    for attempt in range(2):
        ticket = nonce()
        headers = {'X-Confirm-OTA': 'UPDATE', 'X-OTA-Mode': 'development',
                   'X-OTA-Guard': 'ulp-continuation', 'X-ULP-Nonce': f'{ticket:08x}',
                   'Content-Type': 'application/octet-stream'}
        if rollback_previous_slot:
            headers['X-OTA-Rollback'] = 'previous-slot'
        suffix = ' (previous-slot rollback)' if rollback_previous_slot else ''
        print(f'Uploading signed {bundle.manifest["version"]}{suffix}', flush=True)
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


def _print_ota_log_tail(device):
    try:
        diag = device.diagnostics()
    except (DeploymentError, OSError, ValueError, KeyError, http.client.HTTPException):
        return
    log = diag.get('log')
    if not isinstance(log, dict) or not isinstance(log.get('entries'), list):
        return
    relevant = [e['text'] for e in log['entries']
                if isinstance(e, dict) and isinstance(e.get('text'), str)
                and any(tag in e['text'] for tag in ('OTA', 'memory_refused', 'heap'))]
    for line in relevant[-8:]:
        print(f'  [device log] {line}', flush=True)


def run_roundtrip(device, candidate_bundle, baseline_bundle, source):
    candidate_ver = candidate_bundle.manifest['version']
    baseline_ver = baseline_bundle.manifest['version']
    print(f'Round-trip step 1/4: forward LAN OTA {baseline_ver} -> {candidate_ver}', flush=True)
    deploy(device, candidate_bundle, source)

    candidate_error = None
    try:
        print(f'Round-trip step 2/4: verifying {candidate_ver} diagnostics and HCP health', flush=True)
        diag_new = device.diagnostics()
        status_new = device.get('/ota/status')
        door_new = device.mcp_call('get_door_state')
        if diag_new.get('version') != candidate_ver or diag_new.get('elf_sha256') != candidate_bundle.manifest['elf_sha256']:
            raise DeploymentError('Candidate identity mismatch after forward OTA')
        if status_new.get('pending_verify') or status_new.get('boot_confirmed') is not True:
            raise DeploymentError('Candidate boot confirmation is missing')
        if status_new.get('slot') == source['slot']:
            raise DeploymentError('Candidate did not switch OTA slot')
        hcp = diag_new.get('hcp') or {}
        ulp = ((hcp.get('transport') or {}).get('ulp') or {})
        ulp_intact = (
            (source.get('hcp') or {}).get('connected') is False and
            door_new.get('connected') is False and
            ulp.get('verified_at_boot') is True and
            type(ulp.get('cookie')) is int and ulp['cookie'] > 0 and
            type(ulp.get('entries')) is int and ulp['entries'] == 1 and
            all(type(ulp.get(key)) is int and ulp[key] == 0 for key in
                ('pin_faults', 'stack_faults', 'rx_timing_errors', 'tx_timing_errors'))
        )
        if door_new.get('connected') is not True and not ulp_intact:
            raise DeploymentError('Candidate HCP bus is not healthy')
        crash = diag_new.get('crash') or {}
        if crash.get('build_match') in ('matching', 'running'):
            raise DeploymentError(f'Candidate recorded crash dump: {crash.get("status")}')
        heap = diag_new.get('heap') or {}
        print(f'  Candidate {candidate_ver} on {status_new["slot"]}: '
              f'free={heap.get("free_internal")} largest={heap.get("largest_internal")} '
              f'hcp_connected={door_new.get("connected")}', flush=True)

        print(f'Round-trip step 3/4: checking {candidate_ver} OTA readiness and HTTPS stream headroom', flush=True)
        check_report = stable_check(device, stream_probe=False, timeout=45)
        print(f'  /ota/stable/check: state={check_report.get("state")}', flush=True)
        qualify(device)
        probe_report = stable_check(device, stream_probe=True, timeout=60)
        print(f'  /ota/stable/check (stream probe): state={probe_report.get("state")} '
              f'reason={probe_report.get("reason")}', flush=True)
    except (DeploymentError, OSError, ValueError, KeyError, TypeError, AttributeError,
            http.client.HTTPException) as exc:
        candidate_error = exc
        print(f'Candidate check failed on {candidate_ver}: {exc}', file=sys.stderr, flush=True)
        _print_ota_log_tail(device)

    print(f'Round-trip step 4/4: restoring baseline {baseline_ver} via previous-slot rollback', flush=True)
    candidate_status = device.get('/ota/status')
    # A broken candidate MCP endpoint must not prevent a verified rollback.
    identity = candidate_status
    if not identity.get('version') or not identity.get('elf_sha256'):
        identity = device.diagnostics()
    if (identity.get('version') != candidate_ver or
            identity.get('elf_sha256') != candidate_bundle.manifest['elf_sha256'] or
            candidate_status.get('slot') not in ('ota_0', 'ota_1') or
            candidate_status['slot'] == source['slot']):
        raise DeploymentError('Cannot verify the running candidate before rollback')
    deploy(device, baseline_bundle, {**identity, 'slot': candidate_status['slot']},
           rollback_previous_slot=True)
    diag_back = device.diagnostics()
    status_back = device.get('/ota/status')
    if (diag_back.get('version') != baseline_ver or
            diag_back.get('elf_sha256') != baseline_bundle.manifest['elf_sha256'] or
            status_back.get('slot') != source['slot'] or
            status_back.get('pending_verify') or
            status_back.get('boot_confirmed') is not True):
        raise DeploymentError(
            f'Baseline restoration verification failed: running {diag_back.get("version")} '
            f'on {status_back.get("slot")}')
    if candidate_error is not None:
        raise DeploymentError(
            f'Restored {baseline_ver} cleanly on {status_back["slot"]}, '
            f'but candidate {candidate_ver} failed check: {candidate_error}')
    print(f'Round-trip passed: {baseline_ver} ({source["slot"]}) -> '
          f'{candidate_ver} ({status_new["slot"]}, stream_probe_ok) -> '
          f'{baseline_ver} ({status_back["slot"]})')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('device', help='local HTTP origin')
    parser.add_argument('bundle', type=Path, help='directory containing the signed OTA bundle')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--check', action='store_true', help='validate bundle and read status only')
    mode.add_argument('--roundtrip', action='store_true',
                      help='deploy candidate, verify OTA + HTTPS stream probe, and restore baseline')
    mode.add_argument('--rollback-previous-slot', action='store_true',
                      help='return to the confirmed stable image in the inactive slot')
    parser.add_argument('--baseline-bundle', type=Path, default=None,
                        help='explicit local baseline bundle directory for --roundtrip')
    args = parser.parse_args()
    if args.baseline_bundle is not None and not args.roundtrip:
        parser.error('--baseline-bundle requires --roundtrip')
    try:
        bundle = Bundle.load(args.bundle)
        device = Device(args.device)
        diag = device.diagnostics()
        status = device.get('/ota/status')
        if diag['board'] != bundle.manifest['board']:
            raise DeploymentError('Running board differs from the signed target')
        if diag['elf_sha256'] == bundle.manifest['elf_sha256']:
            if args.roundtrip:
                raise DeploymentError('Candidate firmware is already running; restore baseline first')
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
        if args.rollback_previous_slot:
            if running_channel != 'stable' or candidate_channel != 'stable':
                raise DeploymentError('Previous-slot rollback requires stable firmware on both slots')
            if candidate >= running:
                raise DeploymentError('Previous-slot rollback target must be older than the running version')
        else:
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
        source = {**diag, 'slot': status['slot']}
        if args.roundtrip:
            if running_channel != 'stable' or candidate_channel != 'stable':
                raise DeploymentError('Round-trip testing requires stable baseline and candidate releases')
            if status.get('pending_verify') or status.get('boot_confirmed') is not True:
                raise DeploymentError('Running firmware boot confirmation is pending')
            baseline = load_baseline_bundle(
                diag['version'], diag['elf_sha256'], diag['board'],
                diag['hcp']['transport']['ulp']['code_sha'], args.baseline_bundle)
            if baseline.manifest.get('ulp_contract_sha256') != bundle.manifest.get('ulp_contract_sha256'):
                raise DeploymentError('Bundle ULP contract does not match the running baseline')
            run_roundtrip(device, bundle, baseline, source)
        else:
            deploy(device, bundle, source, rollback_previous_slot=args.rollback_previous_slot)
            print(f'Confirmed {bundle.manifest["version"]} and its signed ELF identity')
    except (DeploymentError, OSError, ValueError, KeyError, http.client.HTTPException,
            subprocess.SubprocessError) as error:
        print(f'OTA: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
