"""Isolation and no-actuation contracts for the native-UART diagnostic."""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[2]


class ReferenceCaptureTests(unittest.TestCase):
    def test_isolated_from_product_and_unchanged_passive_experiment(self):
        for path in ('CMakeLists.txt', 'main/CMakeLists.txt'):
            self.assertNotIn('hcp-reference-capture', (ROOT / path).read_text())
        source = (ROOT / 'spikes/hcp-reference-capture/main/main.cpp').read_text()
        guard = source.index('esp_reset_reason() != ESP_RST_POWERON')
        self.assertLess(source.index('std::memcmp(mac, expected_mac'), guard)
        self.assertLess(guard, source.index('uart_param_config('))
        for forbidden in ('nvs_flash_init(', 'esp_ota_begin(', 'esp_restart(', 'ulp_riscv_run(',
                          'esp_wifi_start(', 'uart_readonly_tty'):
            self.assertNotIn(forbidden, source)
        passive = (ROOT / 'spikes/hcp-startup-capture/main/main.cpp').read_text()
        self.assertNotIn('uart_write_bytes(', passive)

    def test_build_and_sign_never_access_a_device(self):
        for name in ('build-hcp-reference-capture.sh', 'sign-reference-capture.sh',
                     'reference-capture-artifact.py'):
            source = (ROOT / 'scripts' / name).read_text()
            for forbidden in ('write_flash', 'erase_flash', '/dev/cu.', 'serial.Serial(', 'POST /ota'):
                self.assertNotIn(forbidden, source)
        signing = (ROOT / 'scripts/sign-reference-capture.sh').read_text()
        self.assertIn('--network none', signing)
        self.assertIn('project-ota.pem:ro', signing)

    def test_protocol_is_independent_and_has_no_command_input(self):
        source = (ROOT / 'spikes/hcp-reference-capture/main/neutral.hpp').read_text()
        self.assertNotIn('hcp_uap1.hpp', source)
        self.assertNotIn('GarageSnapshot', source)
        self.assertNotIn('DoorCommand', source)
        self.assertIn('Unverified transfers are recorded, never acknowledged', source)
        self.assertIn('lost ? Reply{}', source)
