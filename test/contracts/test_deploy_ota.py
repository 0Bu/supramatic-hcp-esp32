"""Exercise OTA client recovery through actual HTTP on loopback."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import importlib.util
import json
from pathlib import Path
import sys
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
                                                   'update_health')] + [ready]
        with patch.object(ota.time, 'sleep'):
            ota.qualify(receiver)
        self.assertEqual(receiver.get.call_args_list, [call('/ota/status')] * 4)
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


if __name__ == '__main__':
    unittest.main()
