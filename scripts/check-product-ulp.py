#!/usr/bin/env python3
"""Actual-ELF product ULP isolation, code identity, RTC and stack checks."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import struct

ROOT=Path(__file__).resolve().parents[1]


def module(name,path):
    spec=importlib.util.spec_from_file_location(name,path)
    result=importlib.util.module_from_spec(spec)
    spec.loader.exec_module(result)
    return result


def symbol_bytes(path,symbol,size):
    data=path.read_bytes();at=struct.unpack_from('<I',data,32)[0]
    stride,count=struct.unpack_from('<HH',data,46)
    for i in range(count):
        section=struct.unpack_from('<10I',data,at+i*stride)
        if section[1]!=8 and section[3]<=symbol and symbol+size<=section[3]+section[5]:
            offset=section[4]+symbol-section[3]
            return data[offset:offset+size]
    raise ValueError('signed ULP contract is not in initialized main image memory')


def check(build):
    generator=module('product_ulp_contract',ROOT/'scripts/product-ulp-contract.py')
    checker=generator.check
    ulp=build/'esp-idf/main/ulp_hcp/ulp_hcp.elf'
    payload,layout,used=generator.contract(ulp)
    main=build/'supramatic-hcp-esp32.elf'
    symbols=checker.symbols(main,94)
    resident_file=build/'esp-idf/main/ulp_resident.json'
    resident=None
    resident_binary=None
    candidate_payload=payload
    if resident_file.exists():
        resident=json.loads(resident_file.read_text())
        importer=module('resident_importer',ROOT/'scripts/prepare-ulp-resident.py')
        raw,source_layout,resident_binary,_,source_metadata=importer.imported(
            ROOT/resident['source_bundle'],resident.get('source_role','source'))
        if resident['contract']!=list(raw) or resident['layout']!=source_layout:
            raise ValueError('resident bridge metadata changed after source verification')
        if symbols.get('hcp_ulp_candidate_contract',(0,0))[1]!=128 or \
           symbol_bytes(main,*symbols['hcp_ulp_candidate_contract'])!=candidate_payload:
            raise ValueError('candidate kernel differs from the checked actual ULP ELF')
        payload=raw
    if symbols.get('hcp_ulp_contract',(0,0))[1]!=128:
        raise ValueError('missing signed ULP contract')
    if symbol_bytes(main,*symbols['hcp_ulp_contract'])!=payload:
        raise ValueError('main/ULP binary or ABI identity mismatch')
    owner=symbols.get('hcp_ulp_retained')
    if owner!=(0x600fe000,372):
        raise ValueError('ULP CPU retention ABI must be RTC FAST 0x600fe000/372')
    if 'hcp_ulp_flash_receipt' in symbols and symbols['hcp_ulp_flash_receipt'] != (0x600fe174,96):
        raise ValueError('HP flash-probe receipt must follow the unchanged CPU retention ABI')
    if 'hcp_ulp_update_receipt' in symbols and symbols['hcp_ulp_update_receipt'] != (0x600fe1d4,276):
        raise ValueError('HP continuation receipt must follow the unchanged owner/flash ABI')
    if resident and symbols.get('hcp_ulp_migration_receipt')!=(0x600fe2e8,220):
        raise ValueError('migration receipt overlaps an existing retained ABI')
    if not resident:
        for name in ('uart_driver_install','uart_set_pin','uart_write_bytes','uart_read_bytes','uart_param_config'):
            if name in symbols:raise ValueError('HP UART owner is still reachable: '+name)
    elif 'spi_flash_op_lock' not in symbols or 'spi_flash_op_unlock' not in symbols:
        raise ValueError('temporary UART keeper is missing the pinned SDK flash exclusion')
    frames=ulp.with_name(ulp.name+'.ltrans0.ltrans.su')
    sizes=[]
    for line in frames.read_text().splitlines():
        fields=line.split('\t')
        if len(fields)!=3 or fields[2]!='static':raise ValueError('unknown/dynamic ULP stack frame')
        sizes.append(int(fields[1]))
    # No recursion or dynamic dispatch is used. Summing all linked frames is
    # conservative; reserve another 128 bytes for assembly startup/save helpers.
    if not sizes or sum(sizes)+128>1024:
        raise ValueError('ULP static stack bound exceeds its protected reservation')
    config=(build/'sdkconfig').read_text()
    if 'CONFIG_ESP32S3_RTCDATA_IN_FAST_MEM=y\n' not in config or 'CONFIG_ULP_COPROC_RESERVE_MEM=8160\n' not in config:
        raise ValueError('ULP/CPU retention memory configuration mismatch')
    image=(build/'supramatic-hcp-esp32.bin').read_bytes()
    if ulp.with_suffix('.bin').read_bytes() not in image:raise ValueError('ULP binary not embedded in application')
    if payload not in image:raise ValueError('ULP identity absent from signed application region')
    if resident_binary is not None and resident_binary not in image:
        raise ValueError('source-compatible fallback kernel is not embedded in the bridge')
    trial='hcp_ulp_update_receipt' in symbols
    if trial and struct.unpack_from('<I',image,376)[0]!=1:
        raise ValueError('retained-ULP trial guard is not bound by signed capabilities')
    result=dict(schema=1,transport='ulp',ota_enabled=False,hardware_validated=False,
                development_ota_trial=('hcp_ulp_update_receipt' in symbols),
                ulp_sha256=hashlib.sha256(ulp.with_suffix('.bin').read_bytes()).hexdigest(),
                contract_sha256=hashlib.sha256(payload).hexdigest(),layout=list(layout),
                static_bytes=used,stack_reserve_bytes=8160-used,stack_frame_sum=sum(sizes),
                assembly_stack_allowance=128,owner_address=owner[0],owner_bytes=owner[1])
    if resident:
        candidate=dict(result,contract=list(candidate_payload),
                       contract_sha256=hashlib.sha256(candidate_payload).hexdigest())
        result.update(ulp_sha256=resident['ulp_sha256'],layout=resident['layout'],
            static_bytes=resident['static_bytes'],stack_reserve_bytes=8160-resident['static_bytes'],
            resident_bridge=resident,candidate=candidate,warm_migration_enabled=False)
    (build/'ulp-contract.json').write_text(json.dumps(result,indent=2)+'\n')
    print('ULP product: sole RTC bus owner, immutable code/ABI and bounded stack verified; '+
          ('explicit development trial only' if trial else 'OTA locked'))
    return result


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('build',type=Path)
    args=parser.parse_args();check(args.build)
