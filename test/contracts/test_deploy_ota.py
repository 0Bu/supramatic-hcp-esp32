"""Exercise OTA client recovery through actual HTTP on loopback."""
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import unittest
from unittest.mock import Mock, call, patch

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('deploy_ota', ROOT / 'scripts/deploy-ota.py')
ota = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = ota
spec.loader.exec_module(ota)


class ClientFlow(unittest.TestCase):
    def test_transient_management_busy_waits_for_admission(self):
        receiver = Mock()
        ready = {'busy': False, 'pending_verify': False, 'development_ota': True,
                 'update_blocked': ''}
        receiver.get.side_effect = [{**ready, 'development_ota': False, 'update_blocked': reason}
                                    for reason in ('update_busy', 'ulp_crc_observation_incomplete',
                                                   'ulp_bus_quiet_observation_incomplete',
                                                   'update_health')] + [ready]
        with patch.object(ota.time, 'sleep'):
            ota.qualify(receiver)
        self.assertEqual(receiver.get.call_args_list, [call('/ota/status')] * 5)
        receiver.post.assert_not_called()

    def test_qualify_skips_scratch_flash_when_restart_enables_ota(self):
        receiver = Mock()
        blocked = {'busy': False, 'pending_verify': False, 'development_ota': False,
                   'update_blocked': 'ulp_previous_attempt_failed'}
        ready = {'busy': False, 'pending_verify': False, 'development_ota': True,
                 'update_blocked': ''}
        restart_ticket = []

        def post(route, headers=None, **_kwargs):
            self.assertEqual(route, '/debug/ulp/restart')
            restart_ticket.append(int(headers['X-ULP-Nonce'], 16))
            return 202, {'message': 'restart scheduled'}

        def get(route):
            if route == '/ota/status':
                return ready if restart_ticket else blocked
            if route == '/debug/ulp':
                return ({'nonce': restart_ticket[0], 'software_reset_observed': True}
                        if restart_ticket else
                        {'nonce': 0, 'software_reset_observed': False})
            raise AssertionError(f'unexpected GET {route}')

        receiver.get.side_effect = get
        receiver.post.side_effect = post
        ota.qualify(receiver)
        receiver.post.assert_called_once()
        self.assertEqual(receiver.post.call_args[0][0], '/debug/ulp/restart')

    def test_check_accepts_only_newer_and_forward_channel_updates(self):
        payload = bytes(range(256)) * 2
        cases = (
            ("0.7.57-dev", "0.7.59", 1),
            ("0.7.58-dev", "0.7.59", 0),
            ("0.7.58-dev", "0.7.58", 1),
            ("0.7.59", "0.7.60", 0),
            ("0.7.59", "0.7.60-dev", 1),
        )
        for current, offered, status in cases:
            with self.subTest(current=current, offered=offered):
                body = ota.Bundle({"version": offered, "board": "atoms3_lite_a131",
                                   "elf_sha256": "2" * 64}, payload)
                receiver = Mock()
                receiver.diagnostics.return_value = {
                    "version": current, "board": "atoms3_lite_a131", "elf_sha256": "1" * 64,
                    "hcp": {"transport": {"ulp": {"code_sha": body.resident_code_sha256}}},
                }
                receiver.get.return_value = {"slot": "ota_0", "development_ota": True}
                args = ["deploy-ota.py", "http://192.0.2.1", "fixture", "--check"]
                with patch.object(sys, "argv", args), patch.object(ota.Bundle, "load", return_value=body), \
                        patch.object(ota, "Device", return_value=receiver):
                    self.assertEqual(ota.main(), status)
                receiver.post.assert_not_called()

    def test_already_installed_accepts_confirmed_usb_baseline_and_rejects_unconfirmed(self):
        payload = bytes(range(256)) * 2
        target_elf = "2" * 64
        body = ota.Bundle({"version": "0.7.75", "board": "atoms3_lite_a131",
                           "elf_sha256": target_elf}, payload)
        cases = (
            ("usb_ready_confirmed", {"pending_verify": False, "phase": "ready", "boot_confirmed": True}, 0),
            ("ota_confirmed", {"pending_verify": False, "phase": "confirmed", "boot_confirmed": True}, 0),
            ("legacy_confirmed_without_flag", {"pending_verify": False, "phase": "confirmed"}, 0),
            ("confirmed_with_non_bool_flag", {"pending_verify": False, "phase": "confirmed", "boot_confirmed": "false"}, 1),
            ("ready_boot_not_confirmed", {"pending_verify": False, "phase": "ready", "boot_confirmed": False}, 1),
            ("ready_without_boot_flag", {"pending_verify": False, "phase": "ready"}, 1),
            ("pending_verify", {"pending_verify": True, "phase": "probation", "boot_confirmed": False}, 1),
            ("fault_phase", {"pending_verify": False, "phase": "fault", "boot_confirmed": False}, 1),
        )
        for label, status_payload, expected_rc in cases:
            with self.subTest(label=label):
                receiver = Mock()
                receiver.diagnostics.return_value = {
                    "version": "0.7.75", "board": "atoms3_lite_a131", "elf_sha256": target_elf,
                    "hcp": {"transport": {"ulp": {"code_sha": body.resident_code_sha256}}},
                }
                receiver.get.return_value = {"slot": "ota_0", "development_ota": True, **status_payload}
                args = ["deploy-ota.py", "http://192.0.2.1", "fixture", "--check"]
                with patch.object(sys, "argv", args), patch.object(ota.Bundle, "load", return_value=body), \
                        patch.object(ota, "Device", return_value=receiver):
                    self.assertEqual(ota.main(), expected_rc)
                receiver.post.assert_not_called()

    def test_retry_requires_receiver_proof_and_rollback_requires_explicit_new_attempt(self):
        origin = {'version': '0.7.58-dev', 'elf_sha256': '1' * 64, 'slot': 'ota_0'}
        second = {'version': '0.7.59', 'elf_sha256': '2' * 64, 'slot': 'ota_1'}
        third = {'version': '0.7.60', 'elf_sha256': '3' * 64, 'slot': 'ota_0'}
        transfers = []
        qualification = []
        restart = {"nonce": 0, "software_reset_observed": False}
        flash = {"nonce": 0, "state": 0, "recoverable": False}
        current = origin
        guard = {}
        failure = ''
        phase = 'ready'
        token = 'a' * 32

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def reply(self, http, item):
                body = json.dumps(item).encode()
                self.send_response(http)
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def do_GET(self):
                routes = {
                    '/session': {'token': token},
                    '/debug/ulp': restart,
                    '/debug/ulp/flash': flash,
                    '/ota/status': {'slot': current['slot'], 'busy': False,
                                    'version': current['version'], 'elf_sha256': current['elf_sha256'],
                                    'board': 'atoms3_lite_a131',
                                    'pending_verify': False, 'boot_confirmed': True,
                                    'phase': phase, 'update_blocked': failure,
                                    'development_ota': not failure, 'hcp_guard': guard},
                }
                self.reply(200 if self.path in routes else 404, routes.get(self.path, {}))

            def do_POST(self):
                nonlocal current, guard, failure, phase
                if self.headers.get('X-Setup-Token') != token:
                    self.reply(403, {'message': 'unauthorized'})
                    return
                if self.path == '/mcp':
                    length = int(self.headers.get('Content-Length', '0'))
                    req = json.loads(self.rfile.read(length))
                    self.reply(200, {
                        'jsonrpc': '2.0',
                        'id': req['id'],
                        'result': {
                            'content': [{'type': 'text', 'text': json.dumps({
                                **current,
                                'board': 'atoms3_lite_a131',
                                'hcp': {'transport': {'ulp': {'code_sha': ''}}, 'counters': {'crc_errors': 0}},
                            })}],
                            'isError': False,
                        },
                    })
                    return
                ticket = int(self.headers['X-ULP-Nonce'], 16)
                if self.path == '/debug/ulp/restart':
                    qualification.append(('RESTART', ticket))
                    restart.update(nonce=ticket, software_reset_observed=True)
                    self.reply(202, {'message': 'restart scheduled'})
                    return
                if self.path == '/debug/ulp/flash':
                    operation = self.headers['X-Confirm-ULP-Flash']
                    qualification.append((operation, ticket))
                    if operation == 'FLASH':
                        flash.update(nonce=ticket, state=7, error=5, recoverable=True)
                    elif operation == 'RECOVER' and flash['recoverable'] and ticket != flash['nonce']:
                        flash.update(nonce=ticket, state=6, restored=True, error=0, recoverable=False)
                        failure = ''
                    else:
                        self.reply(409, {'message': 'wrong flash request'})
                        return
                    self.reply(202, {'message': 'flash test queued'})
                    return
                if self.path != '/ota':
                    self.reply(404, {'message': 'unknown route'})
                    return
                payload = self.rfile.read(int(self.headers['Content-Length']))
                transfers.append((ticket, payload))
                guard = {'nonce': ticket, 'retryable': False}
                if len(transfers) == 1:
                    phase = 'rejected'
                    guard['retryable'] = True
                    self.close_connection = True
                elif len(transfers) == 3:
                    phase = 'ready'
                    failure = 'ulp_previous_attempt_failed'
                    self.reply(202, {'message': 'staged'})
                else:
                    current = second if payload == b'first image' else third
                    phase = 'confirmed'
                    self.reply(202, {'message': 'staged'})

        with ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
            worker = threading.Thread(target=server.serve_forever)
            worker.start()
            try:
                device = ota.Device(f'http://127.0.0.1:{server.server_port}')
                first_bundle = ota.Bundle(second, b'first image')
                final_bundle = ota.Bundle(third, b'second image')
                ota.deploy(device, first_bundle, origin)
                self.assertEqual(len(transfers), 2)
                self.assertNotEqual(transfers[0][0], transfers[1][0])
                self.assertEqual(device.get('/ota/status')['elf_sha256'], second['elf_sha256'])
                with self.assertRaisesRegex(ota.DeploymentError, 'ulp_previous_attempt_failed'):
                    ota.deploy(device, final_bundle, second)
                self.assertEqual(len(transfers), 3)
                self.assertEqual(device.get('/ota/status')['elf_sha256'], second['elf_sha256'])
                with patch.object(ota.time, 'sleep', side_effect=AssertionError('state not observed')):
                    ota.deploy(device, final_bundle, second)
                self.assertEqual([operation for operation, _ in qualification],
                                 ['RESTART', 'FLASH', 'RECOVER'])
                self.assertEqual(len({ticket for _, ticket in qualification}), 3)
                self.assertEqual(device.get('/ota/status')['elf_sha256'], third['elf_sha256'])
                self.assertEqual([p for _, p in transfers],
                                 [b'first image', b'first image', b'second image', b'second image'])
            finally:
                server.shutdown()
                worker.join()

    def test_roundtrip_happy_path_and_probe_failure_always_restore_baseline(self):
        payload = bytes(range(256)) * 2
        baseline_meta = {'version': '0.7.78', 'elf_sha256': '1' * 64, 'slot': 'ota_0'}
        candidate_meta = {'version': '0.7.79', 'elf_sha256': '2' * 64, 'slot': 'ota_1'}
        baseline_bundle = ota.Bundle({**baseline_meta, 'board': 'atoms3_lite_a131'}, payload)
        candidate_bundle = ota.Bundle({**candidate_meta, 'board': 'atoms3_lite_a131'}, payload + b'x')
        token = 'b' * 32
        case = self

        for failure in (None, 'probe', 'mcp', 'crash', 'lost_contact', 'null', 'malformed'):
            with self.subTest(failure=failure):
                current = dict(baseline_meta)
                guard = {}
                stable_status = {'state': 'idle', 'reason': ''}
                restart = {'nonce': 0, 'software_reset_observed': False}
                flash = {'nonce': 0, 'state': 0, 'recoverable': False}
                events = []
                ota_posts = []
                qualified = True

                class RoundtripHandler(BaseHTTPRequestHandler):
                    def log_message(self, *_):
                        pass

                    def reply(self, http, item):
                        body = json.dumps(item).encode()
                        self.send_response(http)
                        self.send_header('Content-Length', str(len(body)))
                        self.end_headers()
                        self.wfile.write(body)

                    def do_GET(self):
                        routes = {
                            '/session': {'token': token},
                            '/debug/ulp': restart,
                            '/debug/ulp/flash': flash,
                            '/ota/stable/status': stable_status,
                            '/ota/status': {
                                'slot': current['slot'], 'busy': False,
                                'version': current['version'], 'elf_sha256': current['elf_sha256'],
                                'board': 'atoms3_lite_a131', 'pending_verify': False,
                                'boot_confirmed': True, 'phase': 'confirmed',
                                'update_blocked': '' if qualified else 'ulp_evidence_or_live_continuity_missing',
                                'development_ota': qualified, 'hcp_guard': guard,
                            },
                        }
                        self.reply(200 if self.path in routes else 404, routes.get(self.path, {}))

                    def do_POST(self):
                        nonlocal current, guard, stable_status, qualified
                        if self.headers.get('X-Setup-Token') != token:
                            self.reply(403, {'message': 'unauthorized'})
                            return
                        if self.path == '/mcp':
                            req = json.loads(self.rfile.read(int(self.headers.get('Content-Length', '0'))))
                            tool = req['params']['name']
                            events.append(('mcp', tool))
                            if current == candidate_meta and failure == 'mcp':
                                self.reply(503, {'message': 'unavailable'})
                                return
                            data = ({
                                **current,
                                'board': 'atoms3_lite_a131',
                                'heap': {'free_internal': 42000, 'largest_internal': 24000},
                                'hcp': {'responder_ready': True, 'bus_seen': True, 'connected': True,
                                        'transport': {'ulp': {'code_sha': baseline_bundle.resident_code_sha256}},
                                        'counters': {'crc_errors': 0}},
                                'crash': {'status': 'none', 'build_match': 'none'},
                                'log': {'entries': [{'text': 'OTA stable=memory_refused stage=probe_stream'}]},
                            } if tool == 'get_diagnostics' else {'connected': True, 'door_state': 'closed'})
                            if current == candidate_meta:
                                if failure == 'null':
                                    data = None
                                if failure == 'malformed' and tool == 'get_diagnostics':
                                    data.update(hcp=['invalid'], log={'entries': [None]})
                                if failure == 'crash' and tool == 'get_diagnostics':
                                    data['crash'] = {'status': 'valid', 'build_match': 'matching'}
                                if failure == 'lost_contact' and tool == 'get_door_state':
                                    data['connected'] = False
                            self.reply(200, {
                                'jsonrpc': '2.0', 'id': req['id'],
                                'result': {'content': [{'type': 'text', 'text': json.dumps(data)}], 'isError': False},
                            })
                            return
                        if self.path == '/ota/stable/check':
                            probe = self.headers.get('X-OTA-Stream-Probe')
                            events.append(('stable_check', probe))
                            if probe == '1':
                                stable_status = (
                                    {'state': 'error', 'reason': 'insufficient_memory'}
                                    if failure == 'probe' else
                                    {'state': 'current', 'reason': 'stream_probe_ok'}
                                )
                            else:
                                stable_status = {'state': 'current', 'reason': ''}
                            self.reply(202, {'ok': True})
                            return
                        ticket = int(self.headers['X-ULP-Nonce'], 16)
                        if self.path == '/debug/ulp/restart':
                            events.append(('restart', current['version']))
                            restart.update(nonce=ticket, software_reset_observed=True)
                            self.reply(202, {'message': 'restart scheduled'})
                            return
                        if self.path == '/debug/ulp/flash':
                            events.append(('flash', current['version']))
                            flash.update(nonce=ticket, state=6, restored=True, error=0, recoverable=False)
                            qualified = True
                            self.reply(202, {'message': 'flash ok'})
                            return
                        if self.path == '/ota':
                            body = self.rfile.read(int(self.headers['Content-Length']))
                            rollback = self.headers.get('X-OTA-Rollback')
                            ota_posts.append((rollback, body))
                            events.append(('ota', rollback))
                            guard = {'nonce': ticket, 'retryable': False}
                            if body == candidate_bundle.payload:
                                case.assertIsNone(rollback)
                                current = dict(candidate_meta)
                                qualified = False
                                restart.update(nonce=0, software_reset_observed=False)
                            elif body == baseline_bundle.payload:
                                case.assertEqual(rollback, 'previous-slot')
                                current = dict(baseline_meta)
                                qualified = True
                            else:
                                case.fail('unexpected payload')
                            self.reply(202, {'message': 'staged'})
                            return
                        self.reply(404, {})

                def fake_load(directory):
                    return baseline_bundle if str(directory) == 'baseline-dir' else candidate_bundle

                with ThreadingHTTPServer(('127.0.0.1', 0), RoundtripHandler) as server:
                    worker = threading.Thread(target=server.serve_forever)
                    worker.start()
                    try:
                        args = ['deploy-ota.py', f'http://127.0.0.1:{server.server_port}',
                                'candidate-dir', '--roundtrip', '--baseline-bundle', 'baseline-dir']
                        with patch.object(sys, 'argv', args), patch.object(ota.Bundle, 'load', side_effect=fake_load):
                            rc = ota.main()
                    finally:
                        server.shutdown()
                        worker.join()

                self.assertEqual(rc, 1 if failure else 0)
                self.assertEqual(current, baseline_meta)
                self.assertEqual(ota_posts, [(None, candidate_bundle.payload), ('previous-slot', baseline_bundle.payload)])
                for probe in (None, '1'):
                    self.assertEqual(('stable_check', probe) in events, failure in (None, 'probe'))
                self.assertIn(('restart', '0.7.79'), events)
                self.assertIn(('flash', '0.7.79'), events)

    def test_roundtrip_preflight_and_rollback_flags(self):
        payload = bytes(range(256)) * 2
        candidate = ota.Bundle({'version': '0.7.79', 'board': 'atoms3_lite_a131', 'elf_sha256': '2' * 64}, payload)
        wrong_baseline = ota.Bundle({'version': '0.7.78', 'board': 'atoms3_lite_a131', 'elf_sha256': '9' * 64}, payload)
        receiver = Mock()
        receiver.diagnostics.return_value = {
            'version': '0.7.78', 'board': 'atoms3_lite_a131', 'elf_sha256': '1' * 64,
            'hcp': {'transport': {'ulp': {'code_sha': candidate.resident_code_sha256}}, 'counters': {'crc_errors': 0}},
        }
        receiver.get.return_value = {'slot': 'ota_0', 'development_ota': True, 'pending_verify': False, 'boot_confirmed': True}
        args = ['deploy-ota.py', 'http://192.0.2.1', 'cand', '--roundtrip', '--baseline-bundle', 'base']
        with patch.object(sys, 'argv', args), patch.object(
                ota.Bundle, 'load', side_effect=lambda p: wrong_baseline if str(p) == 'base' else candidate), \
                patch.object(ota, 'Device', return_value=receiver):
            self.assertEqual(ota.main(), 1)
        receiver.post.assert_not_called()

        # --rollback-previous-slot allows older stable and rejects newer/equal/dev.
        for current, target, expected_rc in (
            ('0.7.79', '0.7.78', 0),
            ('0.7.79', '0.7.79', 0),  # same ELF handled cleanly if ELF matches; different ELF below rejected
            ('0.7.78', '0.7.79', 1),
            ('0.7.79-dev', '0.7.78', 1),
            ('0.7.79', '0.7.78-dev', 1),
        ):
            with self.subTest(current=current, target=target):
                rb_bundle = ota.Bundle({'version': target, 'board': 'atoms3_lite_a131', 'elf_sha256': '1' * 64}, payload)
                rb_dev = Mock()
                rb_dev.diagnostics.return_value = {
                    'version': current, 'board': 'atoms3_lite_a131', 'elf_sha256': '2' * 64,
                    'hcp': {'transport': {'ulp': {'code_sha': rb_bundle.resident_code_sha256}}, 'counters': {'crc_errors': 0}},
                }
                rb_dev.get.return_value = {'slot': 'ota_1', 'development_ota': True, 'pending_verify': False, 'boot_confirmed': True}
                rb_args = ['deploy-ota.py', 'http://192.0.2.1', 'rb', '--rollback-previous-slot']
                with patch.object(sys, 'argv', rb_args), patch.object(ota.Bundle, 'load', return_value=rb_bundle), \
                        patch.object(ota, 'Device', return_value=rb_dev), patch.object(ota, 'deploy') as mock_deploy:
                    if current == target:
                        rb_dev.diagnostics.return_value['elf_sha256'] = '2' * 64
                        self.assertEqual(ota.main(), 1)
                        mock_deploy.assert_not_called()
                    else:
                        self.assertEqual(ota.main(), expected_rc)
                        if expected_rc == 0:
                            mock_deploy.assert_called_once()
                            self.assertTrue(mock_deploy.call_args.kwargs.get('rollback_previous_slot'))
                        else:
                            mock_deploy.assert_not_called()

    def test_load_baseline_bundle_autofetch_cache_and_validation(self):
        payload = bytearray(b'\x00' * 8192)
        payload[448:480] = bytes.fromhex('55' * 32)
        payload = bytes(payload)
        elf = '11' * 32
        code_sha = payload[448:480].hex()
        contract_sha = hashlib.sha256(payload[384:512]).hexdigest()
        manifest = {
            'version': '0.7.79', 'board': 'atoms3_lite_a131', 'transport': 'ulp',
            'profile': 'homekit_matter', 'channel': 'stable',
            'file': 'supramatic-hcp-esp32-0.7.79.bin', 'bytes': len(payload),
            'sha256': hashlib.sha256(payload).hexdigest(), 'elf_sha256': elf,
            'ulp_contract_sha256': contract_sha,
        }
        files = {
            f'{ota.ARCHIVE_BASE_URL}/0.7.79/ota-artifact.json': json.dumps(manifest).encode(),
            f'{ota.ARCHIVE_BASE_URL}/0.7.79/ota-artifact.sig': b'S' * 384,
            f'{ota.ARCHIVE_BASE_URL}/0.7.79/supramatic-hcp-esp32-0.7.79.bin': payload,
        }
        info = {key: manifest[key] for key in (
            'version', 'elf_sha256', 'board', 'profile', 'transport',
            'ulp_contract_sha256', 'channel')}

        def make_urlopen(redirect_url=None, overrides=None):
            mapping = dict(files)
            if overrides:
                mapping.update(overrides)

            class _Resp:
                def __init__(self, url, data):
                    self._url = redirect_url or url
                    self._data = data

                def __enter__(self):
                    return self

                def __exit__(self, *_args):
                    return False

                def geturl(self):
                    return self._url

                def read(self, limit=-1):
                    return self._data[:limit] if limit >= 0 else self._data

            calls = []

            def fake_open(url, timeout=30):
                self.assertEqual(timeout, 30)
                calls.append(url)
                return _Resp(url, mapping[url])

            return fake_open, calls

        with tempfile.TemporaryDirectory() as tmp:
            cache_root = Path(tmp)
            fake_open, open_calls = make_urlopen()
            with patch.object(ota, 'BASELINE_CACHE', cache_root), \
                    patch.object(ota.urllib.request, 'urlopen', side_effect=fake_open), \
                    patch.object(ota.subprocess, 'run', return_value=Mock(returncode=0)), \
                    patch.object(ota, 'image_info', return_value=info):
                first = ota.load_baseline_bundle('0.7.79', elf, 'atoms3_lite_a131', code_sha)
                self.assertEqual(first.payload, payload)
                self.assertEqual(len(open_calls), 3)
                # Subsequent call uses verified cache without network requests.
                second = ota.load_baseline_bundle('0.7.79', elf, 'atoms3_lite_a131', code_sha)
                self.assertEqual(second.payload, payload)
                self.assertEqual(len(open_calls), 3)

                # Corrupt/partial cache entry (missing .bin) recovers by re-fetching.
                (cache_root / '0.7.79' / 'supramatic-hcp-esp32-0.7.79.bin').unlink()
                recovered = ota.load_baseline_bundle('0.7.79', elf, 'atoms3_lite_a131', code_sha)
                self.assertEqual(recovered.payload, payload)
                self.assertEqual(len(open_calls), 6)

                # Identity mismatch does not leave an unverified download in cache_dir.
                for cached_file in (cache_root / '0.7.79').iterdir():
                    cached_file.unlink()
                (cache_root / '0.7.79').rmdir()
                with self.assertRaises(ota.DeploymentError):
                    ota.load_baseline_bundle('0.7.79', 'ff' * 32, 'atoms3_lite_a131', code_sha)
                self.assertFalse((cache_root / '0.7.79').exists())

                # Non-HTTPS redirect and bad signature size fail before caching.
                bad_redirect, _ = make_urlopen(redirect_url='http://example.invalid/x')
                with patch.object(ota.urllib.request, 'urlopen', side_effect=bad_redirect):
                    with self.assertRaises(ota.DeploymentError):
                        ota.load_baseline_bundle('0.7.79', elf, 'atoms3_lite_a131', code_sha)
                self.assertFalse((cache_root / '0.7.79').exists())

                bad_sig, _ = make_urlopen(overrides={f'{ota.ARCHIVE_BASE_URL}/0.7.79/ota-artifact.sig': b'S' * 10})
                with patch.object(ota.urllib.request, 'urlopen', side_effect=bad_sig):
                    with self.assertRaises(ota.DeploymentError):
                        ota.load_baseline_bundle('0.7.79', elf, 'atoms3_lite_a131', code_sha)
                self.assertFalse((cache_root / '0.7.79').exists())

    def test_roundtrip_restores_baseline_on_socket_error_and_checks_ulp_contract(self):
        payload = bytes(range(256)) * 2
        baseline = ota.Bundle({'version': '0.7.79', 'board': 'atoms3_lite_a131',
                               'elf_sha256': '1' * 64, 'ulp_contract_sha256': 'a' * 64}, payload)
        candidate = ota.Bundle({'version': '0.7.80', 'board': 'atoms3_lite_a131',
                                'elf_sha256': '2' * 64, 'ulp_contract_sha256': 'a' * 64}, payload)
        # Transient OSError in Step 2/4 must still run Step 4/4 baseline rollback.
        receiver = Mock()
        receiver.diagnostics.side_effect = [
            OSError('connection reset'),
            {'log': {'entries': []}},
            {'version': '0.7.80', 'elf_sha256': '2' * 64},
            {'version': '0.7.79', 'elf_sha256': '1' * 64},
        ]
        receiver.get.side_effect = [
            {'slot': 'ota_1', 'pending_verify': False, 'boot_confirmed': True},
            {'slot': 'ota_0', 'pending_verify': False, 'boot_confirmed': True},
        ]
        source = {'version': '0.7.79', 'elf_sha256': '1' * 64, 'slot': 'ota_0'}
        with patch.object(ota, 'deploy') as mock_deploy:
            with self.assertRaises(ota.DeploymentError):
                ota.run_roundtrip(receiver, candidate, baseline, source)
        self.assertEqual(mock_deploy.call_count, 2)
        self.assertFalse(bool(mock_deploy.call_args_list[0].kwargs.get('rollback_previous_slot')))
        self.assertTrue(mock_deploy.call_args_list[1].kwargs.get('rollback_previous_slot'))

        # Preflight rejects mismatched ulp_contract_sha256 and non-True boot_confirmed before deploy.
        cand_diff_contract = ota.Bundle({'version': '0.7.80', 'board': 'atoms3_lite_a131',
                                         'elf_sha256': '2' * 64, 'ulp_contract_sha256': 'b' * 64}, payload)
        preflight_dev = Mock()
        preflight_dev.diagnostics.return_value = {
            'version': '0.7.79', 'board': 'atoms3_lite_a131', 'elf_sha256': '1' * 64,
            'hcp': {'transport': {'ulp': {'code_sha': cand_diff_contract.resident_code_sha256}},
                    'counters': {'crc_errors': 0}},
        }
        preflight_dev.get.return_value = {'slot': 'ota_0', 'development_ota': True,
                                          'pending_verify': False, 'boot_confirmed': True}
        args = ['deploy-ota.py', 'http://192.0.2.1', 'cand', '--roundtrip', '--baseline-bundle', 'base']
        with patch.object(sys, 'argv', args), patch.object(
                ota.Bundle, 'load', side_effect=lambda p: baseline if str(p) == 'base' else cand_diff_contract), \
                patch.object(ota, 'Device', return_value=preflight_dev), \
                patch.object(ota, 'deploy') as mock_deploy:
            self.assertEqual(ota.main(), 1)
            mock_deploy.assert_not_called()

        preflight_dev.get.return_value = {'slot': 'ota_0', 'development_ota': True,
                                          'pending_verify': False, 'boot_confirmed': None}
        with patch.object(sys, 'argv', args), patch.object(
                ota.Bundle, 'load', side_effect=lambda p: baseline if str(p) == 'base' else candidate), \
                patch.object(ota, 'Device', return_value=preflight_dev), \
                patch.object(ota, 'deploy') as mock_deploy:
            self.assertEqual(ota.main(), 1)
            mock_deploy.assert_not_called()

    def test_disconnected_roundtrip_accepts_intact_ulp_and_rejects_faulted_ulp(self):
        payload = bytes(range(256)) * 2
        baseline = ota.Bundle({'version': '0.7.79', 'board': 'atoms3_lite_a131',
                               'elf_sha256': '1' * 64, 'ulp_contract_sha256': 'a' * 64}, payload)
        candidate = ota.Bundle({'version': '0.7.80', 'board': 'atoms3_lite_a131',
                                'elf_sha256': '2' * 64, 'ulp_contract_sha256': 'a' * 64}, payload)
        for pin_faults in (0, 1, None):
            receiver = Mock()
            receiver.diagnostics.side_effect = [
                {
                    'version': '0.7.80', 'elf_sha256': '2' * 64,
                    'heap': {'free_internal': 42000, 'largest_internal': 24000},
                    'hcp': {
                        'responder_ready': True, 'bus_seen': False, 'connected': False,
                        'transport': {'ulp': {
                            'verified_at_boot': True, 'cookie': 7, 'entries': 1,
                            'pin_faults': pin_faults, 'stack_faults': 0,
                            'rx_timing_errors': 0, 'tx_timing_errors': 0,
                        }},
                    },
                    'crash': {'status': 'none', 'build_match': 'none'},
                },
                *([{'log': {'entries': []}}] if pin_faults != 0 else []),
                {'version': '0.7.80', 'elf_sha256': '2' * 64},
                {'version': '0.7.79', 'elf_sha256': '1' * 64},
            ]
            receiver.get.side_effect = [
                {'slot': 'ota_1', 'pending_verify': False, 'boot_confirmed': True},
                {'slot': 'ota_1', 'pending_verify': False, 'boot_confirmed': True},
                {'slot': 'ota_0', 'pending_verify': False, 'boot_confirmed': True},
            ]
            receiver.mcp_call.return_value = {'connected': False, 'door_state': 'unknown'}
            source = {
                'version': '0.7.79', 'elf_sha256': '1' * 64, 'slot': 'ota_0',
                'hcp': {'connected': False, 'responder_ready': False},
            }
            with patch.object(ota, 'deploy') as mock_deploy, \
                    patch.object(ota, 'qualify') as mock_qualify, \
                    patch.object(ota, 'stable_check', side_effect=[
                        {'state': 'current', 'reason': ''},
                        {'state': 'current', 'reason': 'stream_probe_ok'},
                    ]):
                if pin_faults != 0:
                    with self.assertRaises(ota.DeploymentError):
                        ota.run_roundtrip(receiver, candidate, baseline, source)
                else:
                    ota.run_roundtrip(receiver, candidate, baseline, source)
            self.assertEqual(mock_deploy.call_count, 2)
            self.assertEqual(mock_qualify.call_count, 0 if pin_faults != 0 else 1)


if __name__ == '__main__':
    unittest.main()
