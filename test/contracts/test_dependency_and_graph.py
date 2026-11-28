import copy
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def load(name):
    spec = importlib.util.spec_from_file_location(name, ROOT / "scripts" / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


lock_checker = load("check-managed-lock")
graph_checker = load("check-target-build")


class DependencyAndGraph(unittest.TestCase):
    def test_profile_lock_inventory(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            for name in lock_checker.EXPECTED_LOCKS:
                (directory / name).write_text("fixture")
            lock_checker.validate_inventory(directory)
            for unexpected in ("dependencies.lock", "dependencies.lock.bus_only", "dependencies.lock.other"):
                path = directory / unexpected
                path.write_text("unexpected resolution")
                with self.assertRaises(ValueError):
                    lock_checker.validate_inventory(directory)
                path.unlink()
            expected = directory / "dependencies.lock.homekit"
            expected.unlink()
            with self.assertRaises(ValueError):
                lock_checker.validate_inventory(directory)
            expected.symlink_to(directory / "dependencies.lock.json")
            with self.assertRaises(ValueError):
                lock_checker.validate_inventory(directory)

    def test_committed_registry_resolution(self):
        manifest = json.loads((ROOT / "dependencies.lock.json").read_text())
        text = (ROOT / "dependencies.lock.homekit").read_text()
        lock_checker.validate(text, manifest)
        sdk_version = (ROOT / "esp-idf-toolchain.txt").read_text().split("@", 1)[0].removeprefix("v")
        changes = [
            text.replace(f"version: {sdk_version}", "version: 0.0.0"),
            text.replace("target: esp32s3", "target: esp32"),
            text.replace(manifest["managed_hashes"]["espressif/mdns"], "0" * 64),
            text.replace("version: 1.12.0", "version: 1.13.0"),
            text.replace("direct_dependencies:", "  extra/component:\n    version: 1.0.0\ndirect_dependencies:"),
        ]
        for changed in changes:
            with self.assertRaises(ValueError):
                lock_checker.validate(changed, manifest)

    def test_compiled_board_binding(self):
        command = [{"file": "/project/main/hcp_bus_esp32.cpp", "command":
                    "c++ -DSUPRAMATIC_BOARD_ATOMS3_LITE_A131=1 -c /project/main/hcp_bus_esp32.cpp"}]
        graph_checker.validate_board("atoms3_lite_a131", command)
        for changed in ([], command * 2, [{**command[0], "command": "c++ -c file.cpp"}],
                        [{**command[0], "command": command[0]["command"].replace("A131=1", "A131=0")}],
                        [{**command[0], "command": command[0]["command"].replace("ATOMS3_LITE_A131=1", "XIAO_BENCH=1")}],
                        [{**command[0], "command": command[0]["command"] + " -DSUPRAMATIC_BOARD_XIAO_BENCH=1"}]):
            with self.assertRaises(ValueError):
                graph_checker.validate_board("atoms3_lite_a131", changed)
        for board in ("autodetect", "xiao_esp32s3_bench"):
            with self.assertRaises(ValueError):
                graph_checker.validate_board(board, command)

    def test_actual_graph_enforces_profile_and_budget(self):
        base_sources = ["app_main.cpp", "hcp_bus.cpp", "hcp_bus_esp32.cpp"]
        bus = {"project_name": "supramatic-hcp-esp32", "target": "esp32s3", "build_components": ["main", "freertos"],
               "build_component_info": {"main": {"sources": base_sources}}}
        bus_config = "CONFIG_SUPRAMATIC_HCP_RESPONDER=y\n"
        graph_checker.validate("bus_only", bus, bus_config, 200000)
        for forbidden in ["homespan", "arduino", "nvs_flash", "esp_wifi", "espcoredump"]:
            wrong = copy.deepcopy(bus)
            wrong["build_components"].append(forbidden)
            with self.assertRaises(ValueError):
                graph_checker.validate("bus_only", wrong, bus_config, 200000)
        hap = {"project_name": "supramatic-hcp-esp32", "target": "esp32s3", "build_components": ["esp_hap_core", "esp_hap_platform", "esp_hap_apple_profiles", "espressif__mdns", "espressif__libsodium", "espcoredump"],
               "build_component_info": {"main": {"sources": base_sources + ["homekit_adapter.cpp", "hap_platform.cpp", "native_wifi.cpp", "provisioning.cpp", "setup_store.cpp", "status_led.cpp", "diagnostics.cpp", "monitoring.cpp", "ota.cpp", "wifi_station_policy.cpp", "network_health.cpp", "syslog.cpp", "syslog_store.cpp", "syslog_udp.cpp", "mcp_server.cpp", "ui.html.gz.S"]}}}
        config = bus_config + "CONFIG_SUPRAMATIC_HOMEKIT=y\n"
        config += "CONFIG_ESP_TASK_WDT_EN=y\nCONFIG_ESP_TASK_WDT_INIT=y\nCONFIG_ESP_TASK_WDT_TIMEOUT_S=60\n"
        config += "CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH=y\nCONFIG_ESP_COREDUMP_DATA_FORMAT_ELF=y\nCONFIG_ESP_COREDUMP_CHECKSUM_SHA256=y\nCONFIG_ESP_COREDUMP_MAX_TASKS_NUM=16\nCONFIG_ESP_COREDUMP_STACK_SIZE=2048\n"
        config += "CONFIG_APP_RETRIEVE_LEN_ELF_SHA=64\n"
        config += "CONFIG_MDNS_ACTION_QUEUE_LEN=8\n"
        config += "".join(f"CONFIG_{setting}=y\n" for setting in
                          ("BOOTLOADER_APP_ROLLBACK_ENABLE", "SECURE_SIGNED_APPS_NO_SECURE_BOOT",
                           "SECURE_SIGNED_APPS_RSA_SCHEME", "SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT"))
        graph_checker.validate("homekit", hap, config, 1400000)
        for wrong_config in (
                config.replace("CONFIG_ESP_TASK_WDT_EN=y\n", ""),
                config.replace("CONFIG_ESP_TASK_WDT_TIMEOUT_S=60", "CONFIG_ESP_TASK_WDT_TIMEOUT_S=20"),
                config + "CONFIG_ESP_TASK_WDT_PANIC=y\n",
                config.replace("CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH=y\n", ""),
                config.replace("CONFIG_APP_RETRIEVE_LEN_ELF_SHA=64", "CONFIG_APP_RETRIEVE_LEN_ELF_SHA=9"),
                config.replace("CONFIG_ESP_COREDUMP_MAX_TASKS_NUM=16", "CONFIG_ESP_COREDUMP_MAX_TASKS_NUM=64"),
                config + "CONFIG_ESP_COREDUMP_CHECK_BOOT=y\n",
                config + "CONFIG_ESP_COREDUMP_CAPTURE_DRAM=y\n",
                config + "CONFIG_ESP_WIFI_IRAM_OPT=y\n",
                config + "CONFIG_ESP_WIFI_RX_IRAM_OPT=y\n",
                config.replace("CONFIG_MDNS_ACTION_QUEUE_LEN=8", "CONFIG_MDNS_ACTION_QUEUE_LEN=16")):
            with self.assertRaises(ValueError):
                graph_checker.validate("homekit", hap, wrong_config, 1400000)
        wrong_name = copy.deepcopy(hap)
        wrong_name["project_name"] = "other-project"
        with self.assertRaises(ValueError):
            graph_checker.validate("homekit", wrong_name, config, 1400000)
        for page in ["ui.html.gz.S"]:
            missing_page = copy.deepcopy(hap)
            missing_page["build_component_info"]["main"]["sources"].remove(page)
            with self.assertRaises(ValueError):
                graph_checker.validate("homekit", missing_page, config, 1400000)
        with self.assertRaises(ValueError):
            graph_checker.validate("homekit", hap, config + "CONFIG_ARDUINO_SELECTIVE_BLE=y\n", 1400000)
        with self.assertRaises(ValueError):
            graph_checker.validate("homekit", bus, config, 1400000)
        with self.assertRaises(ValueError):
            graph_checker.validate("homekit", hap, config, 0x380000)
        with self.assertRaises(ValueError):
            graph_checker.validate("homekit", hap, config.replace(bus_config, ""), 1400000)
        hap["build_component_info"]["main"]["sources"].remove("hcp_bus_esp32.cpp")
        with self.assertRaises(ValueError):
            graph_checker.validate("homekit", hap, config, 1400000)


if __name__ == "__main__":
    unittest.main()
