#!/usr/bin/env python3
"""Sign the isolated neutral native-UART experiment; no device or OTA offer access."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def main():
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import rsa
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--key', required=True, type=Path)
    parser.add_argument('--output-dir', required=True, type=Path)
    args = parser.parse_args()
    if args.key.resolve().is_relative_to(ROOT):
        raise ValueError('private key must be outside the project')
    build = ROOT / 'build/hcp_reference_capture'
    spec = importlib.util.spec_from_file_location('reference_check', ROOT / 'scripts/check-hcp-reference-capture.py')
    checker = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(checker)
    expected_mac = checker.check(build)
    plan = subprocess.check_output(['ninja', '-C', str(build), '-n', '.bin_timestamp'], text=True)
    if 'no work to do.' not in plan or any(line.startswith('[') for line in plan.splitlines()):
        raise ValueError('reference build is stale')
    key = serialization.load_pem_private_key(args.key.read_bytes(), password=None)
    if not isinstance(key, rsa.RSAPrivateKey) or key.key_size != 3072:
        raise ValueError('expected RSA-3072 project key')
    public = key.public_key().public_bytes(serialization.Encoding.PEM,
                                         serialization.PublicFormat.SubjectPublicKeyInfo)
    if public != (ROOT / 'security/ota-public-key.txt').read_bytes():
        raise ValueError('project trust anchor mismatch')
    output = args.output_dir.resolve()
    if not output.is_relative_to(ROOT / 'dist/poc') or output == ROOT / 'dist/poc':
        raise ValueError('expected a new isolated dist/poc directory')
    os.umask(0o077)
    output.mkdir(parents=True, exist_ok=False)
    app = build / 'supramatic-hcp-esp32.bin'
    signed = output / 'supramatic-hcp-esp32-0.0.2-reference-capture.bin'
    subprocess.run(['espsecure.py', 'sign_data', '--version', '2', '--keyfile', str(args.key),
                    '--output', str(signed), str(app)], check=True)
    subprocess.run(['espsecure.py', 'verify_signature', '--version', '2', '--keyfile',
                    str(ROOT / 'security/ota-public-key.txt'), str(signed)], check=True)
    data = signed.read_bytes()
    if not data.startswith(app.read_bytes()) or len(data) > 0x380000 or len(data) % 4096:
        raise ValueError('application changed or application slot/sector span invalid')
    elf = build / 'supramatic-hcp-esp32.elf'
    (output / elf.name).write_bytes(elf.read_bytes())
    inputs = [ROOT / ('scripts/' + name) for name in (
        'build-hcp-reference-capture.sh', 'check-hcp-reference-capture.py',
        'reference-capture-artifact.py', 'sign-reference-capture.sh', 'test-hcp-reference.sh')]
    inputs += [ROOT / 'main/board_profile.hpp', ROOT / 'test/test_hcp_reference.cpp']
    inputs += [ROOT / 'spikes/capture-board.cmake']
    inputs += sorted(p for p in (ROOT / 'spikes/hcp-reference-capture').rglob('*') if p.is_file())
    manifest = dict(schema=1, project='supramatic-hcp-esp32', version='0.0.2-reference-capture',
                    experiment='neutral_native_uart_hcp_reference', board='atoms3_lite_a131',
                    expected_mac=expected_mac, signature_verified=True,
                    signed_file=signed.name, signed_bytes=len(data),
                    signed_sha256=hashlib.sha256(data).hexdigest(),
                    elf_sha256=hashlib.sha256(elf.read_bytes()).hexdigest(),
                    sdk_image=(ROOT / 'esp-idf-toolchain.txt').read_text().strip(),
                    source_sha256={str(p.relative_to(ROOT)): hashlib.sha256(p.read_bytes()).hexdigest()
                                   for p in inputs},
                    neutral_replies_only=True, no_actuator_commands=True,
                    no_ota_receiver=True, no_nvs_initialization=True, no_network=True,
                    hardware_tested=False, install_requires_e4_off=True, install_app_only=True,
                    preserve_all_data_and_boot_selection=True, cold_usb_cycle_required=True)
    (output / 'capture-artifact.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print(json.dumps({k: v for k, v in manifest.items() if k != 'source_sha256'}, indent=2))


if __name__ == '__main__':
    main()
