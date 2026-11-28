#!/usr/bin/env python3
"""Verify the actual target graph/config/image, not just the input defaults."""
import argparse
import json
import shlex
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def validate(profile, description, config, size, resident_bridge=False):
    if profile not in {"bus_only", "homekit", "homekit_matter"}:
        raise ValueError("unsupported build profile")
    components = set(description["build_components"])
    if description.get("project_name") != "supramatic-hcp-esp32":
        raise ValueError("unexpected project name")
    if description["target"] != "esp32s3":
        raise ValueError("wrong build target")
    enabled = set(re.findall(r"(?m)^CONFIG_(SUPRAMATIC_\w+)=y$", config))
    expected = {"SUPRAMATIC_HCP_RESPONDER"}
    sources = {"app_main.cpp", "hcp_bus.cpp", "hcp_bus_esp32.cpp"}
    ulp = "CONFIG_ULP_COPROC_ENABLED=y\n" in config
    if ulp:
        sources.update({"hcp_ulp.cpp", "ulp_hcp.bin.S"})
        if resident_bridge:
            if profile!='homekit_matter':
                raise ValueError('resident bridge outside product profile')
            sources.update({'hcp_ulp_migration.cpp','ulp_resident.bin.S'})
        for setting in ("CONFIG_ULP_COPROC_TYPE_RISCV=y\n",
                        "CONFIG_ULP_COPROC_RESERVE_MEM=8160\n",
                        "CONFIG_ESP32S3_RTCDATA_IN_FAST_MEM=y\n"):
            if setting not in config:
                raise ValueError("ULP owner RTC/configuration mismatch")
        if "ulp" not in components:
            raise ValueError("ULP owner missing from actual SDK graph")
    if profile.startswith("homekit"):
        if ulp: sources.update({"ulp_flash_probe.cpp", "ulp_update_guard.cpp"})
        expected.add("SUPRAMATIC_HOMEKIT")
        sources.update({"homekit_adapter.cpp", "hap_platform.cpp", "native_wifi.cpp", "provisioning.cpp", "setup_store.cpp", "status_led.cpp", "diagnostics.cpp", "monitoring.cpp", "ota.cpp", "wifi_station_policy.cpp", "network_health.cpp", "syslog.cpp", "syslog_store.cpp", "syslog_udp.cpp", "mcp_server.cpp", "ui.html.gz.S"})
    if profile == "homekit_matter":
        expected.add("SUPRAMATIC_MATTER_SETUP")
        sources.update({"matter_setup.cpp", "matter_store.cpp"})
        version = description.get("project_version", "")
        if ulp and not resident_bridge and re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", version):
            sources.update({"ota_release.cpp", "ota_release_source.cpp", "ota-public-key.txt.S"})
            if not {"esp-tls", "json"} <= components:
                raise ValueError("Stable OTA HTTPS components missing from actual build graph")
            for setting in ("MBEDTLS_CERTIFICATE_BUNDLE", "MBEDTLS_HAVE_TIME_DATE"):
                if f"CONFIG_{setting}=y\n" not in config:
                    raise ValueError("Stable OTA TLS trust configuration disabled")
            if ("CONFIG_MBEDTLS_DYNAMIC_BUFFER=y\n" not in config or
                    "CONFIG_MBEDTLS_SSL_KEEP_PEER_CERTIFICATE=y\n" in config):
                raise ValueError("Stable OTA TLS memory configuration mismatch")
        if not {"esp_matter", "chip"} <= components:
            raise ValueError("Matter integration missing from actual build graph")
        if "CONFIG_USE_MINIMAL_MDNS=y" in config or "CONFIG_SPIRAM=y" in config:
            raise ValueError("Matter requires shared platform mDNS and no PSRAM")
        required = {
            "CHIP_FACTORY_NAMESPACE_PARTITION_LABEL": '"factory_data"',
            "CHIP_CONFIG_NAMESPACE_PARTITION_LABEL": '"matter_nvs"',
            "CHIP_COUNTERS_NAMESPACE_PARTITION_LABEL": '"matter_nvs"',
            "CHIP_KVS_NAMESPACE_PARTITION_LABEL": '"matter_nvs"',
            "ESP_MATTER_NVS_PART_NAME": '"matter_nvs"',
            "CUSTOM_COMMISSIONABLE_DATA_PROVIDER": "y",
            "CUSTOM_DEVICE_INSTANCE_INFO_PROVIDER": "y",
            "BT_NIMBLE_ENABLED": "y",
            "WIFI_SCAN_ALL_CHANNEL_MODE": "y",
            "ESP_MATTER_MAX_DYNAMIC_ENDPOINT_COUNT": "3",
            "MAX_GROUPS_PER_FABRIC_PER_ENDPOINT": "30",
        }
        for key, value in required.items():
            if re.findall(rf"(?m)^CONFIG_{key}=(.+)$", config) != [value]:
                raise ValueError(f"hybrid configuration drift: {key}")
    if enabled != expected:
        raise ValueError("actual HCP/HomeKit profile configuration mismatch")
    actual_sources = description["build_component_info"]["main"]["sources"]
    if {Path(path).name for path in actual_sources} != sources:
        raise ValueError("actual main source inventory does not match profile")
    if profile == "bus_only":
        if components & {"homespan", "arduino", "nvs_flash", "esp_wifi", "espressif__libsodium", "espressif__mdns", "espcoredump"}:
            raise ValueError("bus-only profile pulled in a network/flash-writing component")
    else:
        for setting in ("ESP_TASK_WDT_EN", "ESP_TASK_WDT_INIT"):
            if f"CONFIG_{setting}=y\n" not in config:
                raise ValueError("service watchdog disabled")
        if "CONFIG_ESP_TASK_WDT_TIMEOUT_S=60\n" not in config or "CONFIG_ESP_TASK_WDT_PANIC=y\n" in config:
            raise ValueError("unqualified watchdog reset policy")
        if not {"esp_hap_core", "esp_hap_platform", "esp_hap_apple_profiles", "espressif__mdns", "espressif__libsodium", "espcoredump"} <= components:
            raise ValueError("Native HAP integration missing from actual build graph")
        for setting in ("ESP_COREDUMP_ENABLE_TO_FLASH", "ESP_COREDUMP_DATA_FORMAT_ELF", "ESP_COREDUMP_CHECKSUM_SHA256"):
            if f"CONFIG_{setting}=y\n" not in config:
                raise ValueError("HomeKit crash capture configuration mismatch")
        for setting in ("ESP_COREDUMP_CHECK_BOOT", "ESP_COREDUMP_CAPTURE_DRAM"):
            if f"CONFIG_{setting}=y\n" in config:
                raise ValueError("unbounded/early crash capture enabled")
        if "CONFIG_APP_RETRIEVE_LEN_ELF_SHA=64\n" not in config:
            raise ValueError("crash capture requires the complete ELF SHA-256")
        if "CONFIG_ESP_COREDUMP_MAX_TASKS_NUM=16\n" not in config or "CONFIG_ESP_COREDUMP_STACK_SIZE=2048\n" not in config:
            raise ValueError("crash task/stack budget mismatch")
        for setting in ("BOOTLOADER_APP_ROLLBACK_ENABLE", "SECURE_SIGNED_APPS_NO_SECURE_BOOT",
                        "SECURE_SIGNED_APPS_RSA_SCHEME", "SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT"):
            if f"CONFIG_{setting}=y\n" not in config:
                raise ValueError("OTA signature/rollback contract disabled")
        for setting in ("SECURE_BOOT", "SECURE_FLASH_ENC_ENABLED", "BOOTLOADER_APP_ANTI_ROLLBACK",
                        "SECURE_BOOT_BUILD_SIGNED_BINARIES"):
            if f"CONFIG_{setting}=y\n" in config:
                raise ValueError("Unexpected irreversible security or implicit signing configuration")
        if components & {"arduino", "homespan"} or re.search(r"(?m)^CONFIG_ARDUINO_.*=", config):
            raise ValueError("Legacy Arduino/HomeSpan dependency in native HomeKit build")
        if "CONFIG_ESP_WIFI_IRAM_OPT=y\n" in config or "CONFIG_ESP_WIFI_RX_IRAM_OPT=y\n" in config:
            raise ValueError("Wi-Fi IRAM hot paths consume shared ESP32-S3 internal heap")
        if "CONFIG_MDNS_ACTION_QUEUE_LEN=8\n" not in config:
            raise ValueError("mDNS RX action queue budget mismatch")

    if size <= 0 or size > 0x380000 - 0x10000:
        raise ValueError("prototype image exceeds OTA slot headroom or is empty")


def validate_board(board, commands):
    if board != "atoms3_lite_a131":
        raise ValueError("unsupported board")
    expected = "-DSUPRAMATIC_BOARD_ATOMS3_LITE_A131=1"
    compiled = [entry for entry in commands if Path(entry["file"]).name == "hcp_bus_esp32.cpp"]
    if len(compiled) != 1:
        raise ValueError("missing or ambiguous compiled board unit")
    arguments = compiled[0].get("arguments") or shlex.split(compiled[0]["command"])
    actual = [arg for arg in arguments if arg.startswith("-DSUPRAMATIC_BOARD_")]
    if actual != [expected]:
        raise ValueError("compiled board selection does not match requested hardware")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", choices=("bus_only", "homekit", "homekit_matter"))
    parser.add_argument("--board", choices=("atoms3_lite_a131",), default="atoms3_lite_a131")
    parser.add_argument("--build-dir", type=Path)
    args = parser.parse_args()
    try:
        profile = args.profile
        if profile not in {"bus_only", "homekit", "homekit_matter"}:
            raise ValueError("unsupported build profile")
        build = args.build_dir or ROOT / "build" / profile
        description = json.loads((build / "project_description.json").read_text())
        config = (build / "sdkconfig").read_text()
        image = build / description["app_bin"]
        size = image.stat().st_size
        validate(profile, description, config, size,
                 (build/'esp-idf/main/ulp_resident.json').is_file())
        validate_board(args.board, json.loads((build / "compile_commands.json").read_text()))
        if "CONFIG_ULP_COPROC_ENABLED=y\n" in config:
            import subprocess
            subprocess.run([sys.executable, str(ROOT / "scripts/check-product-ulp.py"), str(build)], check=True)
        print(f"{profile}: {args.board} / ESP32-S3, expected component/config graph, {size} image bytes")
    except (OSError, ValueError, KeyError, IndexError) as error:
        raise SystemExit(str(error)) from error


if __name__ == "__main__":
    main()
