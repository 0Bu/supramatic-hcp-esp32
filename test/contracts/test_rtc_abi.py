"""Fail closed on relocation/resize of records consumed across OTA and rollback."""
import importlib.util
import struct
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('rtc_abi', ROOT/'scripts/check-rtc-abi.py')
rtc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(rtc)


def elf(ticket_address=0x50000000, ticket_size=40, report_address=0x50000028, report_size=100):
    labels = ['_ZN10supramatic3ota12_GLOBAL__N_16ticketE',
              '_ZN10supramatic3ota12_GLOBAL__N_116retained_attemptE']
    names = b'\0' + labels[0].encode() + b'\0' + labels[1].encode() + b'\0'
    data = bytearray(1024)
    data[:7] = b'\x7fELF\x01\x01\x01'
    struct.pack_into('<H', data, 18, 94)
    struct.pack_into('<I', data, 32, 64)
    struct.pack_into('<HH', data, 46, 40, 3)
    struct.pack_into('<10I', data, 104, 0, 2, 0, 0, 256, 32, 2, 0, 4, 16)
    struct.pack_into('<10I', data, 144, 0, 3, 0, 0, 512, len(names), 0, 0, 1, 0)
    struct.pack_into('<IIIBBH', data, 256, 1, ticket_address, ticket_size, 1, 0, 1)
    struct.pack_into('<IIIBBH', data, 272, len(labels[0])+2, report_address, report_size, 1, 0, 1)
    data[512:512+len(names)] = names
    return data


class RtcABI(unittest.TestCase):
    def test_kernel_journal_is_appended_without_relocating_legacy_records(self):
        data = elf(ticket_address=0x600fe000, ticket_size=372,
                   report_address=0x3c000000, report_size=128)
        labels = ['hcp_ulp_retained','hcp_ulp_contract','hcp_ulp_flash_receipt',
                  'hcp_ulp_update_receipt','hcp_ulp_migration_receipt']
        names = b'\0'
        entries = []
        for label,address,size in zip(labels,
                (0x600fe000,0x3c000000,0x600fe174,0x600fe1d4,0x600fe2e8),
                (372,128,96,276,220)):
            entries.append((len(names),address,size))
            names += label.encode()+b'\0'
        data[512:512+len(names)] = names
        struct.pack_into('<I',data,144+20,len(names))
        struct.pack_into('<I',data,104+20,16*len(entries))
        for i,entry in enumerate(entries):
            struct.pack_into('<IIIBBH',data,256+i*16,*entry,1,0,1)
        self.assertIn('RTC FAST',self.check_image(data))
        for at,value in ((324,0x600fe174),(328,224),(296,220)):
            bad=bytearray(data)
            struct.pack_into('<I',bad,at,value)
            with self.subTest(at=at),self.assertRaises(ValueError): self.check_image(bad)

    def test_trial_receipt_follows_the_unchanged_owner_and_flash_receipt(self):
        data = elf(ticket_address=0x600fe000, ticket_size=372,
                   report_address=0x3c000000, report_size=128)
        first = b'\0hcp_ulp_retained\0hcp_ulp_contract\0'
        second = first + b'hcp_ulp_flash_receipt\0'
        names = second + b'hcp_ulp_update_receipt\0'
        data[512:512+len(names)] = names
        struct.pack_into('<I', data, 144+20, len(names))
        struct.pack_into('<I', data, 104+20, 64)
        struct.pack_into('<I', data, 272, len(b'\0hcp_ulp_retained\0'))
        struct.pack_into('<IIIBBH', data, 288, len(first), 0x600fe174, 96, 1, 0, 1)
        struct.pack_into('<IIIBBH', data, 304, len(second), 0x600fe1d4, 276, 1, 0, 1)
        self.assertIn('RTC FAST', self.check_image(data))
        for at, value in ((308, 0x600fe000), (308, 0x600fe1d8), (312, 272)):
            bad=bytearray(data)
            struct.pack_into('<I',bad,at,value)
            with self.subTest(at=at), self.assertRaises(ValueError): self.check_image(bad)

    def test_independent_flash_probe_cannot_overlap_the_owner(self):
        data = elf(ticket_address=0x600fe000, ticket_size=372,
                   report_address=0x3c000000, report_size=128)
        prefix = b'\0hcp_ulp_retained\0hcp_ulp_contract\0'
        names = prefix + b'hcp_ulp_flash_receipt\0'
        data[512:512+len(names)] = names
        struct.pack_into('<I', data, 144+20, len(names))
        struct.pack_into('<I', data, 104+20, 48)
        struct.pack_into('<I', data, 272, len(b'\0hcp_ulp_retained\0'))
        struct.pack_into('<IIIBBH', data, 288, len(prefix), 0x600fe174, 96, 1, 0, 1)
        self.assertIn('RTC FAST', self.check_image(data))
        for at, value in ((292, 0x600fe000), (292, 0x600fe178), (296, 100)):
            bad = bytearray(data)
            struct.pack_into('<I', bad, at, value)
            with self.subTest(at=at), self.assertRaises(ValueError):
                self.check_image(bad)

    def test_ulp_fast_retention_is_a_distinct_checked_family(self):
        data = elf(ticket_address=0x600fe000, ticket_size=372, report_address=0x3c000000, report_size=128)
        names = b'\0hcp_ulp_retained\0hcp_ulp_contract\0'
        data[512:512+len(names)] = names
        struct.pack_into('<I', data, 144+20, len(names))
        struct.pack_into('<I', data, 272, len(b'\0hcp_ulp_retained\0'))
        self.assertIn('RTC FAST', self.check_image(data))
        for at, value in ((260,0x50000000),(264,324),(280,127)):
            bad = bytearray(data); struct.pack_into('<I',bad,at,value)
            with self.subTest(at=at), self.assertRaises(ValueError): self.check_image(bad)

    def check_image(self, data):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/'app.elf'
            path.write_bytes(data)
            return rtc.check(path)

    def test_deployed_layout(self):
        self.assertIn('verified', self.check_image(elf()))

    def test_relocation_or_size_is_rejected(self):
        for change in [{'ticket_address': 0x50000004}, {'ticket_size': 44},
                       {'report_address': 0x50000030}, {'report_size': 104}]:
            with self.subTest(change=change), self.assertRaisesRegex(ValueError, 'RTC ABI mismatch'):
                self.check_image(elf(**change))

    def test_capability_record_requires_the_bus_context(self):
        data = elf()
        data[900:913] = b'SMHCP-CAPS-v1'
        with self.assertRaisesRegex(ValueError, 'bus context'):
            self.check_image(data)

    def test_wrong_architecture_and_missing_symbol(self):
        data = elf()
        data[18] = 0
        with self.assertRaises(ValueError):
            self.check_image(data)
        data = elf()
        data[512:512+len(data[512:].split(b'\0', 2)[1])+1] = bytes(len(data[512:].split(b'\0', 2)[1])+1)
        with self.assertRaises(ValueError):
            self.check_image(data)
