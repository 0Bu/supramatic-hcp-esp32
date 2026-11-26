#!/usr/bin/env python3
"""Check actual PoC graph, shared RTC layout and ULP stack headroom; no hardware claims."""
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import sys

ROOT = Path(__file__).resolve().parents[1]


def check_riscv_instructions(code):
    """Walk RV32IMC instruction boundaries, not arbitrary matching data bytes."""
    at = 0
    while at < len(code):
        half = int.from_bytes(code[at:at + 2], "little")
        width = 4 if half & 3 == 3 else 2
        if at + width > len(code):
            raise ValueError("truncated ULP instruction")
        if width == 4 and half & 0x7f == 0x0f:
            raise ValueError("FENCE traps on the tested S3 ULP; use a compiler barrier")
        at += width


def check_ulp_instructions(path):
    data = path.read_bytes()
    offset = struct.unpack_from("<I", data, 32)[0]
    stride, count = struct.unpack_from("<HH", data, 46)
    for i in range(count):
        section = struct.unpack_from("<10I", data, offset + i * stride)
        if section[2] & 4:  # SHF_EXECINSTR; do not decode data/debug sections.
            check_riscv_instructions(data[section[4]:section[4] + section[5]])


def symbols(path, machine):
    data = path.read_bytes()
    if data[:7] != b"\x7fELF\x01\x01\x01" or struct.unpack_from("<H", data, 18)[0] != machine:
        raise ValueError("unexpected ELF architecture")
    offset = struct.unpack_from("<I", data, 32)[0]
    stride, count = struct.unpack_from("<HH", data, 46)
    sections = [struct.unpack_from("<10I", data, offset + i * stride) for i in range(count)]
    out = {}
    for section in sections:
        if section[1] != 2:
            continue
        strings = sections[section[6]]
        names = data[strings[4]:strings[4] + strings[5]]
        for at in range(section[4], section[4] + section[5], section[9]):
            name, addr, size, _, _, _ = struct.unpack_from("<IIIBBH", data, at)
            label = names[name:].split(b"\0", 1)[0].decode("ascii")
            out[label] = (addr, size)
    return out


def check_io_sequence(code, tx):
    """Six fixed-width instructions: wait, one GPIO access, post-I/O timestamp."""
    if len(code) != 24:
        raise ValueError("GPIO deadline window acquired extra instructions")
    words = struct.unpack("<6I", code)
    for i in (0, 4):
        if words[i] & 0xfffff07f != 0xc0002073:
            raise ValueError("GPIO window lost its cycle observation")
    for i in (1, 5):
        if words[i] & 0xfe00707f != 0x40000033:
            raise ValueError("GPIO window lost its target-relative subtraction")
    branch = words[2]
    immediate = ((branch >> 31) << 12) | (((branch >> 7) & 1) << 11) | \
                (((branch >> 25) & 63) << 5) | (((branch >> 8) & 15) << 1)
    if immediate & 4096:
        immediate -= 8192
    if branch & 0x01f0707f != 0x00004063 or immediate != -8:
        raise ValueError("GPIO wait no longer loops directly on its deadline")
    access = words[3]
    if access & 0x707f != (0x2023 if tx else 0x2003) or \
       (access & 0xfe000f80 if tx else access >> 20):
        raise ValueError("GPIO access is missing or contains an extra address displacement")


def check_io_windows(path, syms):
    data = path.read_bytes()
    offset = struct.unpack_from("<I", data, 32)[0]
    stride, count = struct.unpack_from("<HH", data, 46)
    sections = [struct.unpack_from("<10I", data, offset+i*stride) for i in range(count)]
    counts = {}
    for direction in ("rx", "tx"):
        prefix = "poc_"+direction+"_io_begin_"
        begins = [name for name in syms if name.startswith(prefix)]
        if not begins:
            raise ValueError("missing guarded "+direction+" GPIO window")
        for name in begins:
            end = "poc_"+direction+"_io_end_"+name[len(prefix):]
            start, finish = syms[name][0], syms[end][0]
            section = next(s for s in sections if s[2] & 4 and s[3] <= start < finish <= s[3]+s[5])
            at = section[4]+start-section[3]
            check_io_sequence(data[at:at+finish-start], direction == "tx")
        counts[direction] = len(begins)
    return counts


def source_files():
    files = sorted(p for p in (ROOT / "spikes/ulp-hcp").rglob("*")
                   if p.is_file() and (p.suffix in {".c", ".cpp", ".h"} or p.name in {"CMakeLists.txt", "sdkconfig.defaults", "owner-contract.json"}))
    files += [ROOT / "scripts/ulp-owner-contract.py"]
    files += [ROOT / n for n in ("main/board_profile.hpp", "partitions.csv", "esp-idf-toolchain.txt")]
    return files


def source_hash():
    digest = hashlib.sha256()
    for p in source_files():
        digest.update(str(p.relative_to(ROOT)).encode() + b"\0" + p.read_bytes() + b"\0")
    return digest.hexdigest()


def check(directory):
    desc = json.loads((directory / "project_description.json").read_text())
    cfg = (directory / "sdkconfig").read_text()
    assert desc["target"] == "esp32s3" and desc["project_name"] == "supramatic-hcp-esp32"
    version = desc["project_version"]
    assert version in ("0.0.2-ulp-poc", "0.0.3-ulp-poc")
    generation = 1 if version == "0.0.2-ulp-poc" else 2
    forbidden = {"nvs_flash", "esp_wifi", "esp_netif", "esp_http_server", "chip", "esp_matter", "esp_hap_core", "arduino", "homespan"}
    assert not forbidden.intersection(desc["build_components"]), "PoC acquired network/storage/product services"
    for setting in ["ULP_COPROC_ENABLED=y", "ULP_COPROC_TYPE_RISCV=y", "ULP_COPROC_RESERVE_MEM=6144",
                    "BOOTLOADER_APP_ROLLBACK_ENABLE=y", "SECURE_SIGNED_APPS_NO_SECURE_BOOT=y",
                    "SECURE_SIGNED_APPS_RSA_SCHEME=y", "SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT=y"]:
        assert "CONFIG_" + setting + "\n" in cfg, setting
    commands = json.loads((directory / "compile_commands.json").read_text())
    main = [x for x in commands if x["file"].endswith("/spikes/ulp-hcp/main/main.cpp")]
    assert len(main) == 1 and "-DSUPRAMATIC_BOARD_ATOMS3_LITE_A131=1" in main[0]["command"]
    assert "-DPOC_GENERATION=" + str(generation) in main[0]["command"]
    elf = directory / desc["app_elf"]
    ms = symbols(elf, 94)
    for symbol in ("esp_ota_begin", "esp_ota_write", "esp_ota_set_boot_partition", "nvs_set_blob", "esp_wifi_init"):
        assert symbol not in ms, "unexpected mutating/runtime service: " + symbol
    candidates = list(directory.rglob("ulp_probe.elf"))
    assert len(candidates) == 1
    ulp_elf = candidates[0]
    us = symbols(ulp_elf, 243)
    check_ulp_instructions(ulp_elf)
    io_windows = check_io_windows(ulp_elf, us)
    assert struct.unpack_from("<I", ulp_elf.read_bytes(), 24)[0] == 0
    used = max(addr + size for addr, size in us.values() if size and addr < 6144)
    assert used <= 6144 - 768, "ULP has less than 768 bytes of stack reserve"
    assert ms["ulp_shared"][0] == 0x50000000 + us["shared"][0]
    guard = [v for k, v in ms.items() if k.endswith("5guardE")]
    assert len(guard) == 1 and 0x50001800 <= guard[0][0] and sum(guard[0]) <= 0x50002000
    binary = directory / desc["app_bin"]
    raw = binary.read_bytes()
    assert raw[0x30:0x50].split(b"\0")[0] == version.encode()
    assert hashlib.sha256(elf.read_bytes()).digest() == raw[0xb0:0xd0], "ELF/application mismatch"
    assert b"SMHCP-OTA-v1" not in raw, "PoC must not be a product OTA candidate"
    ulp_binary = ulp_elf.with_suffix(".bin")
    assert ulp_binary.read_bytes() in raw, "main image does not contain the checked ULP binary"
    spec = importlib.util.spec_from_file_location("owner_contract", ROOT / "scripts/ulp-owner-contract.py")
    contract_module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(contract_module)
    contract, identity = contract_module.identity()
    assert hashlib.sha256(ulp_binary.read_bytes()).hexdigest() == contract["ulp_sha256"]
    assert len(ulp_binary.read_bytes()) == contract["ulp_bytes"] == contract["mutable_start"]
    assert us["shared"] == (contract["shared_offset"], contract["shared_bytes"])
    # Mutable state must start beyond the complete initialized image being hashed.
    ulp_data = ulp_elf.read_bytes()
    offset = struct.unpack_from("<I", ulp_data, 32)[0]
    stride, count = struct.unpack_from("<HH", ulp_data, 46)
    for i in range(count):
        section = struct.unpack_from("<10I", ulp_data, offset + i * stride)
        if section[2] & 3 == 3 and section[5]:
            assert section[3] >= contract["mutable_start"], "ULP hash includes mutable initialized state"
    assert ms["poc_owner_identity"][1] == 64
    assert identity + bytes.fromhex(contract["ulp_sha256"]) in raw
    assert "CONFIG_SECURE_FLASH_ENC_ENABLED=y" not in cfg
    manifest = dict(schema=1, project="supramatic-hcp-esp32", version=version,
                    board="atoms3_lite_a131", ota_enabled=False, hardware_validated=False,
                    app_bytes=len(raw), app_sha256=hashlib.sha256(raw).hexdigest(),
                    elf_sha256=raw[0xb0:0xd0].hex(), ulp_bytes=len(ulp_binary.read_bytes()),
                    ulp_sha256=hashlib.sha256(ulp_binary.read_bytes()).hexdigest(), ulp_used_bytes=used,
                    ulp_stack_reserve_bytes=6144-used, guard_address=guard[0][0],
                    uart_timing_measurement="post_io", gpio_io_windows=io_windows,
                    restart_receipt_schema=1,
                    owner_schema=2, owner_contract_sha256=identity.hex(), generation=generation,
                    guard_bytes=guard[0][1], scratch_start=0x780000, scratch_size=0x80000,
                    scratch_passes=8, firmware_handoff_scope="offline_usb_e4_off_only",
                    source_inputs_sha256=source_hash(), app_bin=desc["app_bin"])
    (directory / "poc-artifact.json").write_text(json.dumps(manifest, indent=2) + "\n")
    print(json.dumps(manifest, indent=2))


if __name__ == "__main__":
    check(Path(sys.argv[1]))
