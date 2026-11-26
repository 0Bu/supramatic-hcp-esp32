"""Independent waveform fixtures for the passive startup decoder."""
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('capture', ROOT / 'scripts/decode-hcp-startup-capture.py')
capture = importlib.util.module_from_spec(spec)
spec.loader.exec_module(capture)


def waveform(data, baud=57600, parity='even', bad_stop=False):
    phases = [1, 1]
    for byte in data:
        phases += [0] + [(byte >> i) & 1 for i in range(8)]
        if parity == 'even':
            phases += [byte.bit_count() & 1]
        phases += [0 if bad_stop else 1]
    phases += [1, 1]
    durations = []
    last = 0
    for i, level in enumerate(phases):
        end = round((i + 1) * 2_000_000 / baud)
        if durations and durations[-1][0] == level:
            durations[-1][1] += end - last
        else:
            durations.append([level, end - last])
        last = end
    if len(durations) % 2:
        durations.append([1, 0])
    return [durations[i] + durations[i + 1] for i in range(0, len(durations), 2)]


class StartupCaptureTests(unittest.TestCase):
    def test_observed_startup_prefix(self):
        data = bytes.fromhex('023031323341424344030a01010101')
        result = capture.decode(waveform(data))
        self.assertEqual(result['hex'], data.hex())
        self.assertEqual(result['rejected_frames'], 0)
        self.assertFalse(result['protocol_verified'])

    def test_alternative_baud_is_only_an_explicit_hypothesis(self):
        data = bytes.fromhex('0080280129ff')
        result = capture.decode(waveform(data, 19200, 'none'), baud=19200, parity='none')
        self.assertEqual(result['hex'], data.hex())
        self.assertFalse(result['protocol_verified'])

    def test_bad_stop_is_not_a_received_byte(self):
        result = capture.decode(waveform(b'\x55', bad_stop=True))
        self.assertEqual(result['accepted_bytes'], 0)
        self.assertEqual(result['rejected_frames'], 1)

    def test_sustained_low_is_not_hundreds_of_messages(self):
        result = capture.decode([[0, 10000, 1, 0]])
        self.assertEqual(result['accepted_bytes'], 0)
        self.assertEqual(result['rejected_frames'], 1)

    def test_truncated_waveform_is_explicit(self):
        result = capture.decode([[1, 100, 0, 30]])
        self.assertEqual(result['accepted_bytes'], 0)
        self.assertEqual(result['tail_truncated'], 1)

    def test_invalid_waveform_is_rejected(self):
        for value in ([], [[2, 3, 1, 4]], [[0, 40000, 1, 3]], [[0, 3]], [[0, 0, 1, 0]]):
            with self.assertRaises(ValueError):
                capture.decode(value)

    def test_cli_reports_partial_console_line_and_keeps_following_waveform(self):
        record = dict(event='rmt', index=0, capacity_reached=False, symbols=waveform(b'\x02'))
        with tempfile.NamedTemporaryFile(mode='w', suffix='.log') as stream:
            stream.write('HCP_CAPTURE {"event":"summary","up_us":\n')
            stream.write('HCP_CAPTURE ' + json.dumps(record) + '\n')
            stream.flush()
            result = subprocess.run([sys.executable, str(ROOT / 'scripts/decode-hcp-startup-capture.py'),
                                     stream.name], check=True, capture_output=True, text=True)
        self.assertEqual(json.loads(result.stdout)['candidates'][0]['hex'], '02')
        error = json.loads(result.stderr)
        self.assertEqual(error['incomplete_console_line_numbers'], [1])
        self.assertFalse(error['missing_bytes_reconstructed'])

    def test_production_graph_and_version_are_not_changed(self):
        project = (ROOT / 'CMakeLists.txt').read_text()
        self.assertNotIn('hcp-startup-capture', project)
        script = (ROOT / 'scripts/build-hcp-startup-capture.sh').read_text()
        self.assertIn('scripts/idf-docker.sh', script)
        self.assertNotIn('write_flash', script)
        source = (ROOT / 'spikes/hcp-startup-capture/main/main.cpp').read_text()
        for forbidden in ('rmt_transmit(', 'uart_write_bytes(', 'esp_restart(', 'nvs_flash_init('):
            self.assertNotIn(forbidden, source)
