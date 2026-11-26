#!/usr/bin/env python3
"""Check deployed ESP32-S3 retained OTA records in the actual ELF, before signing."""
import argparse
import struct
from pathlib import Path


def symbols(data):
    if data[:7] != b'\x7fELF\x01\x01\x01' or struct.unpack_from('<H', data, 18)[0] != 94:
        raise ValueError('expected a little-endian ELF32 Xtensa image')
    offset = struct.unpack_from('<I', data, 32)[0]
    stride, count = struct.unpack_from('<HH', data, 46)
    sections = [struct.unpack_from('<10I', data, offset + i * stride) for i in range(count)]
    result = {}
    for section in sections:
        if section[1] != 2:  # SHT_SYMTAB
            continue
        strings = sections[section[6]]
        names = data[strings[4]:strings[4] + strings[5]]
        if section[9] != 16:
            raise ValueError('unexpected symbol table entry size')
        for at in range(section[4], section[4] + section[5], section[9]):
            name, address, size, _, _, _ = struct.unpack_from('<IIIBBH', data, at)
            label = names[name:].split(b'\0', 1)[0].decode('ascii')
            result[label] = (address, size)
    return result


def check(path):
    data = Path(path).read_bytes()
    table = symbols(data)
    if 'hcp_ulp_contract' in table:
        if table.get('hcp_ulp_retained') != (0x600fe000,372):
            raise ValueError('RTC ABI mismatch for ULP CPU retention')
        if table.get('hcp_ulp_contract', (0,0))[1] != 128:
            raise ValueError('RTC ABI mismatch for signed ULP contract')
        if 'hcp_ulp_flash_receipt' in table and table['hcp_ulp_flash_receipt'] != (0x600fe174,96):
            raise ValueError('HP flash-probe receipt moved into an incompatible RTC region')
        if 'hcp_ulp_update_receipt' in table and table['hcp_ulp_update_receipt'] != (0x600fe1d4,276):
            raise ValueError('HP continuation receipt overlaps an incompatible RTC region')
        if 'hcp_ulp_migration_receipt' in table and table['hcp_ulp_migration_receipt']!=(0x600fe2e8,220):
            raise ValueError('HP migration receipt overlaps an existing retained ABI')
        if ('hcp_ulp_ota_watermarks' in table and
                table['hcp_ulp_ota_watermarks'] != (0x600fe3c4, 40)):
            raise ValueError('HP CRC watermarks overlap an existing retained ABI')
        return 'ULP RTC ABI: RTC FAST 0x600fe000/372; legacy RTC SLOW images incompatible'
    # These two records are consumed across firmware versions, including rollback.
    for suffix, expected in [('6ticketE', (0x50000000, 40)),
                             ('16retained_attemptE', (0x50000028, 100))]:
        found = [value for name, value in table.items() if name.endswith(suffix) and 'supramatic3ota' in name]
        if found != [expected]:
            raise ValueError(f'RTC ABI mismatch for {suffix}: {found}, expected {expected}')
    if b'SMHCP-CAPS-v1' in data:
        extension = [value for name, value in table.items()
                     if name.endswith('12retained_busE') and 'supramatic3ota' in name]
        if extension != [(0x5000008c, 44)]:
            raise ValueError(f'RTC ABI mismatch for bus context: {extension}')
    return 'OTA RTC ABI: ticket=0x50000000/40, report=0x50000028/100 verified'


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('elf', type=Path)
    print(check(parser.parse_args().elf))
