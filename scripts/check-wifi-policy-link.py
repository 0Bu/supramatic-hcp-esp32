#!/usr/bin/env python3
"""Verify native project/CHIP call sites in the linked SDK image, not just source intent."""
import re
import subprocess
import sys
from pathlib import Path

build, profile = Path(sys.argv[1]), sys.argv[2]
if profile not in ('homekit', 'homekit_matter'):
    raise SystemExit('WiFi policy check requires a HomeKit profile')
cache = (build / 'CMakeCache.txt').read_text()
match = re.search(r'^CMAKE_C_COMPILER_AR:FILEPATH=(.+gcc-ar)$', cache, re.M)
if not match:
    raise SystemExit('Cannot derive pinned SDK binutils from compiler archiver')
compiler = Path(match[1])
prefix = compiler.name[:-6]
elf = build / 'supramatic-hcp-esp32.elf'
symbols = subprocess.check_output([str(compiler.with_name(prefix + 'nm')), '--defined-only', str(elf)], text=True)
names = [line.split(maxsplit=2)[2] for line in symbols.splitlines() if len(line.split(maxsplit=2)) == 3]
if '__wrap_esp_wifi_set_config' not in names or 'esp_wifi_set_config' not in names:
    raise SystemExit('Linked image is missing the station policy or real SDK configuration function')
def references(symbol):
    lines = (build / 'supramatic-hcp-esp32.map').read_text().splitlines()
    for index, line in enumerate(lines):
        if line.startswith(symbol + ' '):
            result = [line]
            for following in lines[index + 1:]:
                if not following.startswith((' ', '\t')): break
                result.append(following)
            return '\n'.join(result)
    raise SystemExit(f'No linker cross-reference for {symbol}')

# Xtensa may use an indirect long call through a literal pool. The linker's cross-reference
# table records the resolved symbol for those calls too; textual disassembly alone does not.
wrapped = references('__wrap_esp_wifi_set_config')
if 'wifi_station_policy.cpp.obj' not in references('esp_wifi_set_config'):
    raise SystemExit('Policy does not call the real SDK configuration function')
groups = [('native project', 'libmain.a(native_wifi.cpp.obj)', lambda name: '4wifi5beginE' in name)]
if profile == 'homekit_matter':
    groups.append(('CHIP', 'libCHIP.a(ESP32.NetworkCommissioningDriver.cpp.o)',
                   lambda name: 'ESPWiFiDriver' in name and 'ConnectWiFiNetwork' in name))
for label, reference, selected in groups:
    if not any(selected(name) for name in names):
        raise SystemExit(f'No retained {label} station connect function found')
    if reference not in wrapped:
        raise SystemExit(f'{label} station configuration bypasses the policy')
    print(f'WiFi policy link: {label} SDK references resolve to the first-party boundary')
