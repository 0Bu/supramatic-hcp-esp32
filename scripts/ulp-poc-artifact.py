#!/usr/bin/env python3
"""Sign a checked USB-only ULP image; never flash, serve or create an OTA offer."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def check_fresh_build(build, checker):
    def ninja(*args, directory=build):
        return subprocess.run(["ninja", "-C", str(directory), *args], check=True,
                              capture_output=True, text=True).stdout
    dry = ninja("-n", ".bin_timestamp")
    planned = re.findall(r"(?m)^\[\d+/\d+\] (.+)$", dry)
    # SDK ulp_embed_binary uses a BUILD_ALWAYS external project. A dry run
    # predicts regenerated headers/objects even when the inner graph is clean.
    expected = ["Performing build step for 'ulp_probe'", "No install step for 'ulp_probe'",
                "Completed 'ulp_probe'", "Generating ../../ulp_probe.bin.S",
                "Building CXX object esp-idf/main/CMakeFiles/__idf_main.dir/main.cpp.obj",
                "Building ASM object esp-idf/main/CMakeFiles/__idf_main.dir/__/__/ulp_probe.bin.S.obj",
                "Linking C static library esp-idf/main/libmain.a",
                "Generating esp-idf/esp_system/ld/sections.ld",
                "Linking CXX executable supramatic-hcp-esp32.elf",
                "Generating binary image from built executable"]
    if not planned and "no work to do." in dry:
        return
    if planned != expected:
        raise ValueError("unexpected or stale PoC build plan; rebuild before signing")
    inner = ninja("-n", directory=build / "esp-idf/main/ulp_probe")
    if re.search(r"(?m)^\[\d+/\d+\]", inner) or "no work to do." not in inner:
        raise ValueError("ULP build is stale; rebuild before signing")
    elf_time = (build / "supramatic-hcp-esp32.elf").stat().st_mtime_ns
    inputs = list(checker.source_files()) + list((build / "esp-idf/main/ulp_probe").glob("ulp_probe.*"))
    query = ninja("-t", "query", "supramatic-hcp-esp32.elf").splitlines()
    if len(query) < 3 or not query[1].startswith("  input: CXX_EXECUTABLE_LINKER"):
        raise ValueError("unknown PoC linker graph")
    for line in query[2:]:
        if not line.startswith("    "):
            break
        item = line.strip()
        if not item.startswith("|| "):
            inputs.append(build / item.removeprefix("| "))
    if any(not p.is_file() or p.stat().st_mtime_ns > elf_time for p in inputs):
        raise ValueError("PoC linker/source input is missing or newer than ELF")


def main():
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import rsa
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--key", required=True, type=Path)
    parser.add_argument("--output-dir", required=True, type=Path)
    parser.add_argument("--build-dir", default=ROOT / "build/ulp_bridge_a", type=Path)
    args = parser.parse_args()
    if args.key.resolve().is_relative_to(ROOT):
        parser.error("private signing key must be outside the source/build tree")
    spec = importlib.util.spec_from_file_location("poc_check", ROOT / "scripts/check-ulp-poc.py")
    checker = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(checker)
    build = args.build_dir.resolve()
    if build not in [(ROOT / "build" / p).resolve() for p in ("ulp_bridge_a", "ulp_bridge_b")]:
        raise ValueError("expected isolated A/B diagnostic build directory")
    manifest_path = build / "poc-artifact.json"
    original = json.loads(manifest_path.read_text())
    if original["source_inputs_sha256"] != checker.source_hash():
        raise ValueError("PoC source changed; rebuild before signing")
    checker.check(build)
    if json.loads(manifest_path.read_text()) != original:
        raise ValueError("PoC artifacts changed; rebuild before signing")
    # Reconfiguration/compilation is never hidden inside the signing step.
    check_fresh_build(build, checker)
    key = serialization.load_pem_private_key(args.key.read_bytes(), password=None)
    if not isinstance(key, rsa.RSAPrivateKey) or key.key_size != 3072 or key.public_key().public_numbers().e != 65537:
        raise ValueError("expected project RSA-3072 key with exponent 65537")
    public = key.public_key().public_bytes(serialization.Encoding.PEM, serialization.PublicFormat.SubjectPublicKeyInfo)
    if public != (ROOT / "security/ota-public-key.txt").read_bytes():
        raise ValueError("signing key does not match the project trust anchor")
    output = args.output_dir.resolve()
    if not output.is_relative_to(ROOT / "dist/poc") or output == ROOT / "dist/poc":
        raise ValueError("PoC output must be a new directory under dist/poc")
    os.umask(0o077)
    output.mkdir(parents=True, exist_ok=False)
    public_path = output / "signing-public-key.pem"
    public_path.write_bytes(public)
    signed = output / ("supramatic-hcp-esp32-" + original["version"] + ".bin")
    subprocess.run(["espsecure.py", "sign_data", "--version", "2", "--keyfile", str(args.key),
                    "--output", str(signed), str(build / original["app_bin"])], check=True)
    subprocess.run(["espsecure.py", "verify_signature", "--version", "2", "--keyfile", str(public_path),
                    str(signed)], check=True)
    raw = (build / original["app_bin"]).read_bytes()
    verified = signed.read_bytes()
    if not verified.startswith(raw) or len(verified) > 0x380000:
        raise ValueError("signed image changed the application or exceeds the slot")
    # A USB installation needs an explicit valid-slot selection so the deliberate
    # restart test is not mistaken for a failed OTA probation. Never write it here.
    product_spec = importlib.util.spec_from_file_location("ota_artifact", ROOT / "scripts/ota-artifact.py")
    product = importlib.util.module_from_spec(product_spec)
    product_spec.loader.exec_module(product)
    initial = product.initial_otadata()
    (output / "ota-data-initial.bin").write_bytes(initial)
    (output / "supramatic-hcp-esp32.elf").write_bytes((build / "supramatic-hcp-esp32.elf").read_bytes())
    manifest = dict(original, signature_verified=True, signed_file=signed.name,
                    signed_bytes=len(verified), signed_sha256=hashlib.sha256(verified).hexdigest(),
                    initial_otadata_sha256=hashlib.sha256(initial).hexdigest(),
                    sdk_image=(ROOT / "esp-idf-toolchain.txt").read_text().strip())
    (output / "poc-artifact.json").write_text(json.dumps(manifest, indent=2) + "\n")
    print(json.dumps(manifest, indent=2))


if __name__ == "__main__":
    main()
