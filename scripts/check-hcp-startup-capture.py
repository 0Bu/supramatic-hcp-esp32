#!/usr/bin/env python3
"""Check the isolated receiver's actual target graph and absence of TX call sites."""
import json
from pathlib import Path
import re
import subprocess
import sys


def check(build):
    build = Path(build)
    description = json.loads((build / 'project_description.json').read_text())
    assert description['target'] == 'esp32s3'
    assert description['project_name'] == 'supramatic-hcp-esp32'
    assert description['project_version'] == '0.0.1-startup-capture'
    components = set(description['build_components'])
    assert {'esp_driver_rmt', 'esp_driver_uart', 'main'} <= components
    assert not components & {'esp_wifi', 'nvs_flash', 'esp_netif', 'esp_http_server', 'esp_hap_core'}
    config = (build / 'sdkconfig').read_text()
    assert 'CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y' in config
    assert 'CONFIG_SECURE_SIGNED_APPS_RSA_SCHEME=y' in config
    assert 'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="../../partitions.csv"' in config
    assert 'CONFIG_ULP_COPROC_ENABLED=y' not in config
    commands = json.loads((build / 'compile_commands.json').read_text())
    main = [c for c in commands if c['file'].endswith('/hcp-startup-capture/main/main.cpp')]
    assert len(main) == 1
    command = main[0]['command']
    assert 'SUPRAMATIC_BOARD_ATOMS3_LITE_A131=1' in command
    source = Path(main[0]['file']).read_text()
    for forbidden in ('uart_write_bytes(', 'rmt_transmit(', 'esp_restart(', 'nvs_flash_init(',
                      'esp_ota_begin(', 'ulp_riscv_run(', 'gpio_set_level(tx_pin, 0)'):
        assert forbidden not in source, forbidden
    assert 'esp_reset_reason() != ESP_RST_POWERON' in source
    assert 'std::memcmp(mac, expected_mac' in source
    assert 'expected_mac[6] = {SUPRAMATIC_CAPTURE_MAC}' in source
    binding = re.search(r"(?:^|\s)-DSUPRAMATIC_CAPTURE_MAC=(0x[0-9a-f]{2}(?:,0x[0-9a-f]{2}){5})(?=\s|$)", command)
    assert binding is not None, 'Missing MAC binding in the compiled diagnostic'
    mac = ':'.join(byte[2:] for byte in binding.group(1).split(','))
    assert mac != '00:00:00:00:00:00' and int(mac[:2], 16) & 1 == 0
    obj = build / 'esp-idf/main/CMakeFiles/__idf_main.dir/main.cpp.obj'
    refs = subprocess.check_output(['xtensa-esp32s3-elf-nm', '-u', str(obj)], text=True)
    for forbidden in ('uart_write_bytes', 'rmt_transmit', 'esp_restart', 'esp_ota_begin'):
        assert forbidden not in refs, forbidden
    assert 'rmt_receive' in refs and 'uart_read_bytes' in refs
    print('PASS: pinned S3 receiver graph; board-bound, cold-only, RX-only call sites')
    return mac


if __name__ == '__main__':
    check(sys.argv[1])
