"""Recorded neutral byte conformance, not connected-drive timing acceptance."""
import hashlib
import json
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[2]
FIXTURES = ROOT / 'test/fixtures/hcp'


def crc16(data):
    value = 0xffff
    for byte in data:
        value ^= byte
        for _ in range(8):
            value = (value >> 1) ^ (0xa001 if value & 1 else 0)
    return value


class CapturedHcpTests(unittest.TestCase):
    def test_frozen_fixture_integrity_and_explicit_acceptance_limits(self):
        meta = json.loads((FIXTURES / 'e4-b1-manual-scan.json').read_text())
        data = (FIXTURES / meta['fixture']['file']).read_bytes()
        self.assertEqual(len(data), meta['fixture']['bytes'])
        self.assertEqual(hashlib.sha256(data).hexdigest(), meta['fixture']['sha256'])
        self.assertEqual(meta['board'], 'atoms3_lite_a131')
        self.assertEqual(meta['kind'], 'sanitized_neutral_software_conformance')
        self.assertFalse(meta['automatic_cold_start_accepted'])
        self.assertFalse(meta['physical_timing_accepted'])
        self.assertFalse(meta['hardware_acceptance'])
        self.assertNotIn('capture', meta)

    def test_complete_scan_and_valid_neutral_replies(self):
        rows = (FIXTURES / 'e4-b1-manual-scan.txt').read_text().splitlines()
        addresses, replies, statuses, broadcasts, startups = [], 0, 0, 0, 0
        previous = -1
        for row in rows:
            stamp, rx, tx = row.split()
            self.assertGreaterEqual(int(stamp), previous)
            previous = int(stamp)
            rx = bytes.fromhex(rx)
            tx = b'' if tx == '-' else bytes.fromhex(tx)
            if rx.startswith(bytes.fromhex('02303132334142434403')):
                startups += 1
                self.assertFalse(tx)
                continue
            self.assertEqual(crc16(rx), 0)
            if rx[1] == 0x17 and int.from_bytes(rx[4:6], 'big') == 5:
                addresses.append(rx[0])
                self.assertEqual(bool(tx), rx[0] == 2)
                if tx:
                    self.assertEqual(tx.hex(), '02170a00000205043010ffa8450edf')
            elif rx[0] == 0 and rx[1] == 0x10:
                broadcasts += 1
                self.assertFalse(tx)
            elif rx[0] == 2 and rx[1] == 0x17 and int.from_bytes(rx[4:6], 'big') == 8:
                statuses += 1
                self.assertEqual(len(tx), 21)
                self.assertEqual(tx[7:9], bytes(2))
            if tx:
                replies += 1
                self.assertEqual(crc16(tx), 0)
        self.assertEqual(addresses, list(range(1, 244)))
        self.assertEqual((len(rows), startups, broadcasts, statuses, replies),
                         (4725, 1, 2241, 2239, 2241))

    def test_canary_changes_only_a_recorded_reply(self):
        row = (FIXTURES / 'incorrect-scan-reply.txt').read_text().strip().split()
        original = (FIXTURES / 'e4-b1-manual-scan.txt').read_text().splitlines()[2].split()
        self.assertEqual(row[:2], original[:2])
        self.assertEqual(row[2][:-2], original[2][:-2])
        self.assertNotEqual(row[2][-2:], original[2][-2:])


if __name__ == '__main__':
    unittest.main()
