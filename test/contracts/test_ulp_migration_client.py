"""Contract tests for the ULP migration CLI wrapper over loopback HTTP."""

from __future__ import annotations

from contextlib import redirect_stderr, redirect_stdout
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import importlib.util
import io
import json
from pathlib import Path
import sys
import threading
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location('ulp_migration', ROOT / 'scripts/ulp-migration.py')
mig = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = mig
SPEC.loader.exec_module(mig)

TOKEN = 'b' * 32
SHA_A = 'a' * 64
SHA_B = 'c' * 64


def run_cli(*argv: str) -> tuple[int, str, str]:
    out = io.StringIO()
    err = io.StringIO()
    with redirect_stdout(out), redirect_stderr(err):
        rc = mig.main(list(argv))
    return rc, out.getvalue(), err.getvalue()


class FakeDevice:
    def __init__(self, handler_factory):
        self.server = ThreadingHTTPServer(('127.0.0.1', 0), handler_factory)
        self.port = self.server.server_port
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)

    def __enter__(self):
        self.thread.start()
        return self

    def __exit__(self, *_):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=2)


def send_json(handler: BaseHTTPRequestHandler, status: int, data: object) -> None:
    body = json.dumps(data).encode()
    handler.send_response(status)
    handler.send_header('Content-Type', 'application/json')
    handler.send_header('Content-Length', str(len(body)))
    handler.end_headers()
    handler.wfile.write(body)


def send_text(handler: BaseHTTPRequestHandler, status: int, text: str) -> None:
    body = text.encode()
    handler.send_response(status)
    handler.send_header('Content-Type', 'text/plain')
    handler.send_header('Content-Length', str(len(body)))
    handler.end_headers()
    handler.wfile.write(body)


class UlpMigrationClientTest(unittest.TestCase):
    def test_status_is_read_only(self) -> None:
        seen = []
        receipt = {
            'nonce': 0x12345678,
            'phase': 5,
            'error': 0,
            'owner_confirmed': True,
            'source_sha256': SHA_A,
            'target_sha256': SHA_A,
        }

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def do_GET(self):
                seen.append(('GET', self.path))
                if self.path == '/debug/ulp/migration':
                    send_json(self, 200, receipt)
                    return
                send_text(self, 404, 'Not found')

            def do_POST(self):
                seen.append(('POST', self.path))
                send_text(self, 500, 'Unexpected POST')

        with FakeDevice(Handler) as dev:
            rc, out, err = run_cli(f'http://127.0.0.1:{dev.port}', 'status', '--json')
        self.assertEqual(rc, 0, err)
        self.assertEqual(seen, [('GET', '/debug/ulp/migration')])
        self.assertEqual(json.loads(out), receipt)

    def test_status_rejects_non_object_json(self) -> None:
        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def do_GET(self):
                send_json(self, 200, [])

        with FakeDevice(Handler) as dev:
            rc, _, err = run_cli(f'http://127.0.0.1:{dev.port}', 'status')
        self.assertEqual(rc, 1)
        self.assertIn('ULP migration:', err)
        self.assertIn('expected JSON object response', err)

    def test_same_pass_connect_override_and_headers(self) -> None:
        prior_nonce = 0x47afd713
        state = {
            'receipt': {
                'nonce': prior_nonce,
                'phase': 6,
                'error': 36,
                'owner_confirmed': True,
                'restored': True,
                'source_sha256': SHA_A,
                'target_sha256': SHA_A,
            },
            'polls': 0,
            'posts': [],
            'hosts': [],
            'origins': [],
        }

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def do_GET(self):
                state['hosts'].append(self.headers.get('Host'))
                if self.path == '/session':
                    send_json(self, 200, {'token': TOKEN})
                    return
                if self.path == '/debug/ulp/migration':
                    state['polls'] += 1
                    r = dict(state['receipt'])
                    if r.get('phase') == 4 and state['polls'] >= 3:
                        r['phase'] = 5
                        r['error'] = 0
                        r['owner_confirmed'] = False
                        state['receipt'] = r
                    send_json(self, 200, r)
                    return
                send_text(self, 404, 'Not found')

            def do_POST(self):
                state['hosts'].append(self.headers.get('Host'))
                state['origins'].append(self.headers.get('Origin'))
                if self.headers.get('X-Setup-Token') != TOKEN:
                    send_text(self, 403, 'Invalid update session')
                    return
                action = self.headers.get('X-ULP-Action')
                nonce_hex = self.headers.get('X-ULP-Nonce', '')
                state['posts'].append((self.path, action, self.headers.get('X-ULP-Mode'), nonce_hex))
                state['receipt'] = {
                    'nonce': int(nonce_hex, 16),
                    'phase': 4,
                    'error': 0,
                    'owner_confirmed': False,
                    'source_sha256': SHA_A,
                    'target_sha256': SHA_A,
                }
                send_text(self, 202, 'Single neutral kernel handoff scheduled; no OTA or NVS write')

        with FakeDevice(Handler) as dev, patch.object(mig.time, 'sleep'):
            origin = f'http://supramatic-hcp-esp32.local:{dev.port}'
            rc, out, err = run_cli(origin, 'same', '--connect', '127.0.0.1')

        self.assertEqual(rc, 0, err)
        self.assertEqual(err, '')
        self.assertEqual(len(state['posts']), 1)
        path, action, mode, nonce_hex = state['posts'][0]
        self.assertEqual((path, action, mode), ('/debug/ulp/migration', 'same', 'development'))
        self.assertRegex(nonce_hex, r'^[0-9a-f]{8}$')
        self.assertNotEqual(int(nonce_hex, 16), 0)
        self.assertNotEqual(int(nonce_hex, 16), prior_nonce)
        expected_netloc = f'supramatic-hcp-esp32.local:{dev.port}'
        self.assertTrue(all(h == expected_netloc for h in state['hosts']))
        self.assertEqual(state['origins'], [f'http://{expected_netloc}'])
        self.assertIn(f'confirm --nonce {nonce_hex} --confirm-drive NORMAL_NO_07', out)

    def test_same_rejection_fails_fast_with_device_message(self) -> None:
        state = {'polls': 0}

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def do_GET(self):
                if self.path == '/session':
                    send_json(self, 200, {'token': TOKEN})
                    return
                if self.path == '/debug/ulp/migration':
                    state['polls'] += 1
                    send_json(self, 200, {'nonce': 0, 'phase': 0, 'error': 0})
                    return
                send_text(self, 404, 'Not found')

            def do_POST(self):
                send_text(self, 409, 'Fresh stationary drive and neutral source owner required')

        with FakeDevice(Handler) as dev:
            rc, out, err = run_cli(f'http://127.0.0.1:{dev.port}', 'same', '--timeout', '30')

        self.assertEqual(rc, 1)
        self.assertEqual(out, '')
        self.assertEqual(state['polls'], 1)
        self.assertIn('HTTP 409', err)
        self.assertIn('Fresh stationary drive and neutral source owner required', err)

    def test_same_failure_and_lost_post_response(self) -> None:
        state = {
            'receipt': {
                'nonce': 0x00000011,
                'phase': 0,
                'error': 0,
                'owner_confirmed': False,
                'source_sha256': SHA_A,
                'target_sha256': SHA_A,
            },
            'post_count': 0,
            'drop_post': True,
        }

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def do_GET(self):
                if self.path == '/session':
                    send_json(self, 200, {'token': TOKEN})
                    return
                if self.path == '/debug/ulp/migration':
                    send_json(self, 200, state['receipt'])
                    return
                send_text(self, 404, 'Not found')

            def do_POST(self):
                state['post_count'] += 1
                nonce_val = int(self.headers['X-ULP-Nonce'], 16)
                state['receipt'] = {
                    'nonce': nonce_val,
                    'phase': 6,
                    'error': 36,
                    'keeper_errors': 7,
                    'owner_confirmed': False,
                    'restored': True,
                    'source_sha256': SHA_A,
                    'target_sha256': SHA_A,
                }
                if state['drop_post']:
                    self.connection.close()
                    return
                send_text(self, 202, 'Single neutral kernel handoff scheduled')

        with FakeDevice(Handler) as dev, patch.object(mig.time, 'sleep'):
            rc, out, err = run_cli(f'http://127.0.0.1:{dev.port}', 'same')
        self.assertEqual(rc, 1)
        self.assertEqual(state['post_count'], 1)
        self.assertIn('polling receipt', err)
        self.assertIn('recover --nonce', out)
        self.assertIn('--confirm-drive NORMAL_NO_07', out)

    def test_candidate_preflight_blocks_until_same_confirmed(self) -> None:
        state = {
            'receipt': {
                'nonce': 0x11111111,
                'phase': 5,
                'error': 0,
                'owner_confirmed': False,
                'source_sha256': SHA_A,
                'target_sha256': SHA_A,
            },
            'posts': 0,
        }

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def do_GET(self):
                if self.path == '/session':
                    send_json(self, 200, {'token': TOKEN})
                    return
                if self.path == '/debug/ulp/migration':
                    send_json(self, 200, state['receipt'])
                    return
                send_text(self, 404, 'Not found')

            def do_POST(self):
                state['posts'] += 1
                nonce_val = int(self.headers['X-ULP-Nonce'], 16)
                state['receipt'] = {
                    'nonce': nonce_val,
                    'phase': 5,
                    'error': 0,
                    'owner_confirmed': False,
                    'source_sha256': SHA_A,
                    'target_sha256': SHA_B,
                }
                send_text(self, 202, 'Single neutral kernel handoff scheduled')

        with FakeDevice(Handler) as dev, patch.object(mig.time, 'sleep'):
            origin = f'http://127.0.0.1:{dev.port}'
            rc_unconf, _, err_unconf = run_cli(origin, 'candidate')
            self.assertEqual(rc_unconf, 1)
            self.assertEqual(state['posts'], 0)
            self.assertIn('Confirmed same-kernel trial is required', err_unconf)

            state['receipt'] = {
                'nonce': 0x22222222,
                'phase': 5,
                'error': 0,
                'owner_confirmed': True,
                'source_sha256': SHA_A,
                'target_sha256': SHA_B,
            }
            rc_mismatch, _, _ = run_cli(origin, 'candidate')
            self.assertEqual(rc_mismatch, 1)
            self.assertEqual(state['posts'], 0)

            state['receipt']['target_sha256'] = SHA_A
            rc_ok, out_ok, err_ok = run_cli(origin, 'candidate', '--json')
            self.assertEqual(rc_ok, 0, err_ok)
            self.assertEqual(err_ok, '')
            self.assertEqual(state['posts'], 1)
            self.assertEqual(json.loads(out_ok)['target_sha256'], SHA_B)

    def test_confirm_recover_rejection_lost_response_and_argument_validation(self) -> None:
        state = {
            'posts': [],
            'mode': 'ok',
            'receipt': {
                'nonce': 0x47afd713,
                'phase': 5,
                'error': 0,
                'owner_confirmed': False,
                'restored': False,
                'source_sha256': SHA_A,
                'target_sha256': SHA_A,
            },
        }

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def do_GET(self):
                if self.path == '/session':
                    send_json(self, 200, {'token': TOKEN})
                    return
                if self.path == '/debug/ulp/migration':
                    send_json(self, 200, state['receipt'])
                    return
                send_text(self, 404, 'Not found')

            def do_POST(self):
                action = self.headers.get('X-ULP-Action')
                nonce_hex = self.headers.get('X-ULP-Nonce')
                confirm = self.headers.get('X-Confirm-Drive')
                state['posts'].append((action, nonce_hex, confirm))
                if state['mode'] == 'reject_recover':
                    send_text(
                        self,
                        409,
                        'Verified original kernel and explicit E4 normal-operation observation required',
                    )
                    return
                if state['mode'] == 'drop_recorded':
                    state['receipt']['owner_confirmed'] = True
                    if action == 'recover':
                        state['receipt']['phase'] = 6
                        state['receipt']['restored'] = True
                    self.connection.close()
                    return
                if state['mode'] == 'drop_unrecorded':
                    self.connection.close()
                    return
                state['receipt']['owner_confirmed'] = True
                if action == 'recover':
                    state['receipt']['phase'] = 6
                    state['receipt']['restored'] = True
                msg = (
                    'Kernel trial accepted; fresh restart/flash proofs required before OTA'
                    if action == 'confirm'
                    else 'Original kernel recovered; failed trial retained and fresh OTA proofs required'
                )
                send_text(self, 200, msg)

        with FakeDevice(Handler) as dev:
            origin = f'http://127.0.0.1:{dev.port}'
            bad_cases = (
                (origin, 'confirm'),
                (origin, 'confirm', '--nonce', '47afd713'),
                (origin, 'confirm', '--nonce', '47afd713', '--confirm-drive', 'WRONG'),
                (origin, 'recover', '--nonce', '00000000', '--confirm-drive', 'NORMAL_NO_07'),
                (origin, 'recover', '--nonce', '47AFD713', '--confirm-drive', 'NORMAL_NO_07'),
                (origin, 'recover', '--nonce', 'short', '--confirm-drive', 'NORMAL_NO_07'),
                (origin, 'status', '--nonce', '47afd713'),
                (origin, 'same', '--confirm-drive', 'NORMAL_NO_07'),
                (origin, 'same', '--timeout', '0'),
                (origin, 'same', '--timeout', 'nan'),
                (origin, 'same', '--timeout', 'inf'),
                ('https://127.0.0.1', 'status'),
                ('http://127.0.0.1/extra', 'status'),
                ('http://127.0.0.1?q=1', 'status'),
                ('http://' + 'u' + ':p' + '@127.0.0.1', 'status'),
            )
            for argv in bad_cases:
                with self.subTest(argv=argv):
                    rc, _, err = run_cli(*argv)
                    self.assertEqual(rc, 1)
                    self.assertIn('ULP migration:', err)
            self.assertEqual(state['posts'], [])

            # Rejected recover must fail with HTTP 409 even when receipt has owner_confirmed=True
            state['receipt']['owner_confirmed'] = True
            state['mode'] = 'reject_recover'
            rc_rej, _, err_rej = run_cli(
                origin, 'recover', '--nonce', '47afd713', '--confirm-drive', 'NORMAL_NO_07'
            )
            self.assertEqual(rc_rej, 1)
            self.assertIn('HTTP 409', err_rej)
            self.assertIn('Verified original kernel', err_rej)

            # Lost response unrecorded fails
            state['receipt'].update(phase=5, owner_confirmed=False, restored=False)
            state['mode'] = 'drop_unrecorded'
            rc_unrec, _, err_unrec = run_cli(
                origin, 'confirm', '--nonce', '47afd713', '--confirm-drive', 'NORMAL_NO_07'
            )
            self.assertEqual(rc_unrec, 1)
            self.assertIn('confirm was not recorded', err_unrec)

            # Lost response recorded on confirm succeeds
            state['mode'] = 'drop_recorded'
            rc_rec_c, out_rec_c, err_rec_c = run_cli(
                origin, 'confirm', '--nonce', '47afd713', '--confirm-drive', 'NORMAL_NO_07'
            )
            self.assertEqual(rc_rec_c, 0, err_rec_c)
            self.assertIn('confirm verified from receipt after lost response', out_rec_c)

            # Lost response recorded on recover requires phase==6 and restored==True
            state['mode'] = 'drop_unrecorded'
            state['receipt'].update(phase=5, owner_confirmed=True, restored=False)
            rc_rec_r_bad, _, err_rec_r_bad = run_cli(
                origin, 'recover', '--nonce', '47afd713', '--confirm-drive', 'NORMAL_NO_07'
            )
            self.assertEqual(rc_rec_r_bad, 1)
            self.assertIn('recover was not recorded', err_rec_r_bad)

            state['mode'] = 'drop_recorded'
            rc_rec_r_ok, out_rec_r_ok, err_rec_r_ok = run_cli(
                origin, 'recover', '--nonce', '47afd713', '--confirm-drive', 'NORMAL_NO_07'
            )
            self.assertEqual(rc_rec_r_ok, 0, err_rec_r_ok)
            self.assertIn('recover verified from receipt after lost response', out_rec_r_ok)

            # Normal HTTP 200 text/plain flow surfaces exact device message
            state['mode'] = 'ok'
            state['receipt'].update(phase=5, owner_confirmed=False, restored=False)
            rc_c, out_c, err_c = run_cli(
                origin, 'confirm', '--nonce', '47afd713', '--confirm-drive', 'NORMAL_NO_07'
            )
            self.assertEqual(rc_c, 0, err_c)
            self.assertEqual(err_c, '')
            self.assertIn('Kernel trial accepted', out_c)

            rc_r, out_r, err_r = run_cli(
                origin, 'recover', '--nonce', '47afd713', '--confirm-drive', 'NORMAL_NO_07', '--json'
            )
            self.assertEqual(rc_r, 0, err_r)
            self.assertEqual(err_r, '')
            self.assertTrue(json.loads(out_r)['restored'])


if __name__ == '__main__':
    unittest.main()
