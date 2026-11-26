#!/usr/bin/env python3
"""Check the isolated native-UART reference graph and absent product capabilities."""
import json
from pathlib import Path
import re
import subprocess
import sys


def check(build):
    build = Path(build)
    d = json.loads((build / 'project_description.json').read_text())
    assert d['target'] == 'esp32s3'
    assert d['project_name'] == 'supramatic-hcp-esp32'
    assert d['project_version'] == '0.0.2-reference-capture'
    components = set(d['build_components'])
    assert {'main', 'esp_driver_uart'} <= components
    assert not components & {'esp_wifi', 'esp_netif', 'nvs_flash', 'esp_http_server',
                             'esp_hap_core', 'arduino', 'esp_matter', 'ulp'}
    config = (build / 'sdkconfig').read_text()
    for setting in ('CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y',
                    'CONFIG_SECURE_SIGNED_APPS_RSA_SCHEME=y',
                    'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="../../partitions.csv"'):
        assert setting in config
    assert 'CONFIG_ULP_COPROC_ENABLED=y' not in config
    entries = json.loads((build / 'compile_commands.json').read_text())
    units = [e for e in entries if e['file'].endswith('/hcp-reference-capture/main/main.cpp')]
    assert len(units) == 1
    command = units[0]['command']
    assert 'SUPRAMATIC_BOARD_ATOMS3_LITE_A131=1' in command
    source = Path(units[0]['file']).read_text()
    guard = source.index('esp_reset_reason() != ESP_RST_POWERON')
    assert source.index('std::memcmp(mac, expected_mac') < guard < source.index('uart_param_config(')
    assert 'expected_mac[6] = {SUPRAMATIC_CAPTURE_MAC}' in source
    binding = re.search(r"(?:^|\s)-DSUPRAMATIC_CAPTURE_MAC=(0x[0-9a-f]{2}(?:,0x[0-9a-f]{2}){5})(?=\s|$)", command)
    assert binding is not None, 'Missing MAC binding in the compiled diagnostic'
    mac = ':'.join(byte[2:] for byte in binding.group(1).split(','))
    assert mac != '00:00:00:00:00:00' and int(mac[:2], 16) & 1 == 0
    obj = build / 'esp-idf/main/CMakeFiles/__idf_main.dir/main.cpp.obj'
    refs = subprocess.check_output(['xtensa-esp32s3-elf-nm', '-u', str(obj)], text=True)
    assert 'uart_write_bytes' in refs and 'uart_read_bytes' in refs
    symbols = subprocess.check_output(['xtensa-esp32s3-elf-nm', '-S', str(obj)], text=True)
    stacks = [line.split() for line in symbols.splitlines() if line.endswith('task_stackE')]
    assert len(stacks) == 1 and int(stacks[0][1], 16) == 6144, 'native stack byte allocation'
    for forbidden in ('esp_restart', 'esp_ota_begin', 'nvs_flash_init', 'ulp_riscv_run',
                      'esp_wifi_start', 'uart_readonly_tty'):
        assert forbidden not in refs
    print('PASS: S3/MAC-bound cold-only neutral UART graph; no ULP/NVS/network/OTA')
    return mac


if __name__ == '__main__':
    check(sys.argv[1])
