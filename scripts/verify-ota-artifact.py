#!/usr/bin/env python3
"""Verify a local OTA bundle against the project trust anchor using the pinned SDK."""
import argparse
import hashlib
import importlib.util
import json
import re
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PINNED_IMAGE = re.compile(r'^[A-Za-z0-9._-]+@sha256:([0-9a-f]{64})\Z')
spec = importlib.util.spec_from_file_location('ota_artifact', ROOT/'scripts/ota-artifact.py')
artifact = importlib.util.module_from_spec(spec)
spec.loader.exec_module(artifact)

def verify(args):
    directory = args.directory.resolve()
    if not directory.is_relative_to(ROOT):
        raise ValueError('OTA bundle must be inside this checkout')
    raw = (directory/'ota-artifact.json').read_bytes()
    signature = directory/'ota-artifact.sig'
    if signature.is_file():
        from cryptography.hazmat.primitives import hashes, serialization
        from cryptography.hazmat.primitives.asymmetric import padding
        anchor = serialization.load_pem_public_key((ROOT/'security/ota-public-key.txt').read_bytes())
        anchor.verify(signature.read_bytes(), raw,
                      padding.PSS(mgf=padding.MGF1(hashes.SHA256()), salt_length=32),
                      hashes.SHA256())
    elif not args.resident_only:
        raise ValueError('signed bundle index required')
    info = json.loads(raw)
    if args.resident_only and info.get('transport') != 'ulp':
        raise ValueError('resident import requires a ULP bundle')
    if info.get('profile', 'homekit') not in ('homekit', 'homekit_matter'):
        raise ValueError('unsupported firmware profile')
    if info.get('profile') == 'homekit_matter':
        matter_sdk = info.get('matter_sdk_image')
        if args.resident_only:
            match = PINNED_IMAGE.fullmatch(matter_sdk) if isinstance(matter_sdk, str) else None
            if not match or match.group(1) == '0' * 64:
                raise ValueError('Matter SDK provenance is missing or not digest-pinned')
        elif matter_sdk != (ROOT/'esp-matter-toolchain.txt').read_text().strip():
            raise ValueError('Matter SDK provenance differs from the pinned SDK')
    name = info['file']
    if Path(name).name != name or not name.endswith('.bin'):
        raise ValueError('invalid artifact path')
    data = (directory/name).read_bytes()
    if len(data) != info['bytes'] or not 8192 <= len(data) <= 0x380000 or hashlib.sha256(data).hexdigest() != info['sha256']:
        raise ValueError('artifact length/hash mismatch')
    if any(info.get(k) != v for k,v in artifact.image_info(data).items()):
        raise ValueError('signed identity does not match manifest')
    if info.get('transport') == 'ulp':
        ulp = (directory/'ulp_hcp.bin').read_bytes()
        digest = hashlib.sha256(ulp).hexdigest()
        if digest != data[416:448].hex() or digest != info.get('ulp_binary_sha256') or ulp not in data:
            raise ValueError('ULP binary differs from signed code identity')
        report = (directory/'ulp-contract.json').read_bytes()
        if signature.is_file() and artifact.sha(report) != info['ulp_report_sha256']:
            raise ValueError('ULP report differs from signed bundle index')
        ulp_report = json.loads(report)
        if 'resident_bridge' in ulp_report:
            candidate=(directory/'ulp_candidate.bin').read_bytes()
            contract=bytes(ulp_report['candidate']['contract'])
            if len(contract)!=128 or contract not in data or candidate not in data or \
               hashlib.sha256(candidate).digest()!=contract[32:64]:
                raise ValueError('candidate kernel differs from its signed bridge identity')
    if hashlib.sha256((directory/'supramatic-hcp-esp32.elf').read_bytes()).hexdigest() != info['elf_sha256']:
        raise ValueError('matching ELF missing')
    if not args.resident_only:
        size = info['unsigned_bytes']
        if type(size) is not int or not 0 < size < len(data) or \
                artifact.sha(data[:size]) != info['unsigned_sha256']:
            raise ValueError('signed payload does not match the indexed unsigned image')
        for filename,key in [('bootloader.bin','bootloader_sha256'),('partition-table.bin','partition_table_sha256')]:
            if hashlib.sha256((directory/filename).read_bytes()).hexdigest() != info[key]:
                raise ValueError('bootstrap artifact mismatch')
        initial = (directory/'ota-data-initial.bin').read_bytes()
        if initial != artifact.initial_otadata() or hashlib.sha256(initial).hexdigest() != info['initial_otadata_sha256']:
            raise ValueError('invalid initial boot baseline')
    subprocess.run(['espsecure.py', 'verify_signature', '--version', '2', '--keyfile',
                    str(ROOT/'security/ota-public-key.txt'), str(directory/name)], check=True)
    print(f'OTA bundle verified: {info["version"]}, {info["sha256"]}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--resident-only', action='store_true',
                        help='allow an older app-signed ULP bundle for resident import only')
    parser.add_argument('directory', type=Path)
    args = parser.parse_args()
    try:
        verify(args)
    except Exception as exc:
        raise SystemExit(f'OTA verification failed: {exc}') from exc

if __name__ == '__main__':
    main()
