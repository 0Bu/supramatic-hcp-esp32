#!/usr/bin/env python3
"""Import an authenticated legacy resident for a source-compatible OTA bridge.

Runs inside the pinned SDK. Does not sign, contact a device or grant migration.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    result = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(result)
    return result


def imported(directory,role='source'):
    directory = directory.resolve()
    if not directory.is_relative_to(ROOT):
        raise ValueError('resident bundle must be inside this checkout')
    subprocess.run([sys.executable, str(ROOT/'scripts/verify-ota-artifact.py'), '--resident-only', str(directory)], check=True)
    info = json.loads((directory/'ota-artifact.json').read_text())
    if info.get('profile') != 'homekit_matter' or info.get('transport') != 'ulp':
        raise ValueError('native HAP/Matter ULP source required')
    metadata = json.loads((directory/'ulp-contract.json').read_text())
    if metadata.get('owner_bytes') != 372:
        raise ValueError('a direct, fixed-owner source bundle is required')
    checker = module('product_checker', ROOT/'scripts/check-product-ulp.py')
    elf = directory/'supramatic-hcp-esp32.elf'
    symbols = checker.module('poc_checker', ROOT/'scripts/check-ulp-poc.py').symbols(elf,94)
    if symbols.get('hcp_ulp_retained') != (0x600fe000,372):
        raise ValueError('source owner retention layout differs')
    symbol='hcp_ulp_contract'
    feature_symbol='hcp_ulp_target_intents'
    filename='ulp_hcp.bin'
    if role=='candidate':
        if 'resident_bridge' not in metadata:
            raise ValueError('candidate resident requires a verified bridge bundle')
        metadata=metadata['candidate']
        symbol='hcp_ulp_candidate_contract'
        feature_symbol='hcp_ulp_candidate_target_intents'
        filename='ulp_candidate.bin'
    raw = checker.symbol_bytes(elf,*symbols[symbol])
    image = (directory/info['file']).read_bytes()
    binary = (directory/filename).read_bytes()
    digest = lambda data: hashlib.sha256(data).hexdigest()
    if len(raw) != 128 or raw not in image or (role=='source' and raw != image[384:512]) or \
       digest(raw) != metadata['contract_sha256'] or \
       digest(binary) != metadata['ulp_sha256'] or raw[32:64].hex() != digest(binary):
        raise ValueError('signed source, ELF, resident and layout identities differ')
    layout = metadata['layout']
    if len(layout) != 19 or any(type(n) is not int or n<0 or n>65535 for n in layout):
        raise ValueError('invalid resident layout')
    # Freeze the compatibility surface, not the responder's private C++ layout.
    if [layout[i] for i in (0,2,4,5,6,7,8,9,10,11,13,14,15,18)] != \
       [1,80,24,104,104,44,136,16,32,144,16,48,64,28]:
        raise ValueError('unsupported public resident ABI')
    abi = struct.pack('<19I',*layout)+struct.pack('<8I',1,372,0,140,180,280,324,48)
    if raw[96:128] != hashlib.sha256(abi).digest():
        raise ValueError('layout is not authenticated by the signed contract')
    target_intents=0
    if feature_symbol in symbols:
        feature=checker.symbol_bytes(elf,*symbols[feature_symbol])
        if len(feature) != 4 or (target_intents := int.from_bytes(feature, 'little')) > 3:
            raise ValueError('invalid signed resident intent capability')
    metadata=dict(metadata,target_intents=target_intents)
    return raw, layout, binary, info, metadata


def header(raw, layout, used, target_intents=False):
    fields = struct.unpack('<6I',raw[8:32])
    arr = lambda data: '{'+','.join(str(n) for n in data)+'}'
    return ('// Generated from an RSA-verified resident bundle; never edit.\n#pragma once\n'
            '#define HCP_ULP_CONTRACT_BYTES '+arr(raw)+'\n'
            '#define HCP_ULP_CONTRACT {'+arr(raw[:8])+','+
            ','.join(str(n)+'U' for n in fields)+','+
            ','.join(arr(raw[a:a+32]) for a in (32,64,96))+'}\n'
            '#define HCP_ULP_LAYOUT '+arr(layout)+'\n'
            '#define HCP_ULP_STATIC_BYTES '+str(used)+'U\n'
            '#define HCP_ULP_RESIDENT_TARGET_INTENTS '+str(int(target_intents))+'U\n')


def write(path, data):
    if not path.exists() or path.read_bytes() != data:
        path.write_bytes(data)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--bundle',type=Path,required=True)
    p.add_argument('--header',type=Path,required=True)
    p.add_argument('--binary',type=Path,required=True)
    p.add_argument('--metadata',type=Path,required=True)
    p.add_argument('--role',choices=('source','candidate'),default='source')
    a = p.parse_args()
    raw, layout, binary, info, metadata = imported(a.bundle,a.role)
    write(a.header,header(raw,layout,metadata['static_bytes'],metadata['target_intents']).encode())
    write(a.binary,binary)
    manifest = dict(schema=1, source_bundle=str(a.bundle.resolve().relative_to(ROOT)),
                    source_role=a.role,
                    source_version=info['version'], source_image_sha256=info['sha256'],
                    source_elf_sha256=info['elf_sha256'], contract=list(raw), layout=layout,
                    ulp_sha256=metadata['ulp_sha256'], static_bytes=metadata['static_bytes'],
                    target_intents=metadata['target_intents'],
                    hardware_validated=False, warm_migration_enabled=False)
    write(a.metadata,(json.dumps(manifest,indent=2)+'\n').encode())
    print('Resident bridge prepared from verified source '+info['version']+'; no migration granted')


if __name__ == '__main__':
    main()
