"""The optional hybrid graph preserves native pins and isolates commissioning storage."""
import importlib.util
import json
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[2]

def load(name):
    spec = importlib.util.spec_from_file_location(name, ROOT / 'scripts' / f'{name}.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module

lock = load('check-managed-lock')
graph = load('check-target-build')

class MatterGraph(unittest.TestCase):
    def test_hybrid_resolution_preserves_native_pins(self):
        manifest = json.loads((ROOT / 'dependencies.lock.json').read_text())
        text = (ROOT / 'dependencies.lock.homekit_matter').read_text()
        lock.validate(text, manifest, matter=True)
        for name, version in manifest['managed'].items():
            self.assertEqual(manifest['matter']['managed'][name], version)
            self.assertEqual(manifest['matter']['managed_hashes'][name], manifest['managed_hashes'][name])
        sdk_version = (ROOT / 'esp-idf-toolchain.txt').read_text().split('@', 1)[0].removeprefix('v')
        with self.assertRaises(ValueError):
            lock.validate(text.replace(f'version: {sdk_version}', 'version: 0.0.0'), manifest, matter=True)

    def test_hybrid_graph_requires_isolated_storage_and_individual_codes(self):
        sources = ['app_main.cpp', 'hcp_bus.cpp', 'hcp_bus_esp32.cpp', 'homekit_adapter.cpp', 'hap_platform.cpp', 'native_wifi.cpp',
                   'provisioning.cpp', 'setup_store.cpp', 'status_led.cpp',
                   'ui.html.gz.S', 'diagnostics.cpp', 'monitoring.cpp', 'ota.cpp', 'wifi_station_policy.cpp', 'network_health.cpp', 'syslog.cpp', 'syslog_store.cpp', 'syslog_udp.cpp', 'mcp_server.cpp', 'matter_setup.cpp', 'matter_store.cpp']
        description = {'project_name': 'supramatic-hcp-esp32', 'target': 'esp32s3',
            'build_components': ['esp_hap_core', 'esp_hap_platform', 'esp_hap_apple_profiles', 'espressif__mdns', 'espressif__libsodium', 'esp_matter', 'chip', 'espcoredump'],
            'build_component_info': {'main': {'sources': sources}}}
        config = 'CONFIG_SUPRAMATIC_HCP_RESPONDER=y\nCONFIG_SUPRAMATIC_HOMEKIT=y\n'
        config += (ROOT / 'profiles/homekit/sdkconfig.defaults').read_text()
        config += (ROOT / 'profiles/homekit_matter/sdkconfig.defaults').read_text()
        # Generated config has one resolved value for each option.
        resolved = {}
        for line in config.splitlines():
            if line.startswith('CONFIG_') and '=' in line:
                key,value=line.split('=',1); resolved[key]=value
        config = ''.join(key+'='+value+'\n' for key,value in resolved.items())
        graph.validate('homekit_matter', description, config, 2_000_000)
        for changed in (config.replace('="matter_nvs"', '="nvs"'),
                        config.replace('CONFIG_WIFI_SCAN_ALL_CHANNEL_MODE=y', ''),
                        config.replace('CONFIG_CUSTOM_COMMISSIONABLE_DATA_PROVIDER=y', ''),
                        config.replace('CONFIG_ESP_MATTER_MAX_DYNAMIC_ENDPOINT_COUNT=3',
                                       'CONFIG_ESP_MATTER_MAX_DYNAMIC_ENDPOINT_COUNT=2'),
                        config.replace('CONFIG_ESP_MATTER_MAX_DYNAMIC_ENDPOINT_COUNT=3',
                                       'CONFIG_ESP_MATTER_MAX_DYNAMIC_ENDPOINT_COUNT=16'),
                        config.replace('CONFIG_MAX_GROUPS_PER_FABRIC_PER_ENDPOINT=30',
                                       'CONFIG_MAX_GROUPS_PER_FABRIC_PER_ENDPOINT=4'),
                        config.replace('CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y', ''),
                        config.replace('CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT=y', ''),
                        config.replace('CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH=y', ''),
                        config.replace('CONFIG_MDNS_ACTION_QUEUE_LEN=8',
                                       'CONFIG_MDNS_ACTION_QUEUE_LEN=16'),
                        config + 'CONFIG_ESP_WIFI_IRAM_OPT=y\n',
                        config + 'CONFIG_ESP_WIFI_RX_IRAM_OPT=y\n',
                        config + 'CONFIG_USE_MINIMAL_MDNS=y\n', config + 'CONFIG_SPIRAM=y\n'):
            with self.assertRaises(ValueError):
                graph.validate('homekit_matter', description, changed, 2_000_000)
