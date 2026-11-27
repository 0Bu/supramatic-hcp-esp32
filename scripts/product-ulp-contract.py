#!/usr/bin/env python3
"""Generate a checked signed-image contract from the actual product ULP ELF."""
import argparse
import hashlib
import importlib.util
from pathlib import Path
import struct

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('poc_checker', ROOT/'scripts/check-ulp-poc.py')
check = importlib.util.module_from_spec(spec)
spec.loader.exec_module(check)


def contract(elf):
    data = elf.read_bytes()
    symbols = check.symbols(elf, 243)
    offset = struct.unpack_from('<I',data,32)[0]
    stride,count = struct.unpack_from('<HH',data,46)
    sections = [struct.unpack_from('<10I',data,offset+i*stride) for i in range(count)]
    allocated = [s for s in sections if s[2]&2 and s[5]]
    if any(s[1] == 14 and s[5] for s in sections):
        raise ValueError('ULP constructors are not executed by SDK startup')
    immutable = min(s[3] for s in allocated if s[2]&1)
    if any(s[3]+s[5] > immutable for s in allocated if not s[2]&1):
        raise ValueError('immutable ULP sections must precede mutable data')
    used = max(s[3]+s[5] for s in allocated)
    if used > 8160-1024:
        raise ValueError(f'ULP static use {used} leaves less than 1024-byte stack reserve')
    check.check_ulp_instructions(elf)
    check.check_io_windows(elf,symbols)
    if any(name in symbols for name in ('malloc','free','_Znwj','printf','__cxa_guard_acquire','__gxx_personality_v0')):
        raise ValueError('heap, logging or C++ runtime in ULP owner')
    binary = elf.with_suffix('.bin').read_bytes()
    address, size = symbols['layout']
    section = next(s for s in allocated if s[3] <= address and address+size <= s[3]+s[5])
    at = section[4]+address-section[3]
    layout = struct.unpack('<'+str(size//2)+'H',data[at:at+size])
    shared = symbols['shared']
    if layout[0]!=1 or shared[1]!=layout[1] or shared[0] % 8:
        raise ValueError('ULP mailbox symbol/layout mismatch')
    fields = (1,8160,immutable,shared[0],shared[1],layout[5])
    payload = struct.pack('<8s6I', b'HCPULP1', *fields)
    payload += hashlib.sha256(binary).digest()+hashlib.sha256(binary[:immutable]).digest()
    payload += hashlib.sha256(struct.pack('<'+str(len(layout))+'I',*layout)+struct.pack('<8I',1,372,0,140,180,280,324,48)).digest()
    assert len(payload)==128
    return payload,layout,used


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--ulp-elf',type=Path,required=True)
    parser.add_argument('--header',type=Path,required=True)
    parser.add_argument('--macro-prefix',choices=('HCP_ULP','HCP_ULP_CANDIDATE'),default='HCP_ULP')
    args=parser.parse_args()
    raw,layout,used=contract(args.ulp_elf)
    text='// Generated from actual ULP code/layout; never edit.\n#pragma once\n'
    text+='#define HCP_ULP_CONTRACT_BYTES {'+','.join(str(x) for x in raw)+'}\n'
    fields=struct.unpack('<6I',raw[8:32])
    arrays=['{'+','.join(str(x) for x in raw[a:b])+'}' for a,b in ((0,8),(32,64),(64,96),(96,128))]
    text+='#define HCP_ULP_CONTRACT {'+arrays[0]+','+','.join(str(x)+'U' for x in fields)+','+','.join(arrays[1:])+'}\n'
    text+='#define HCP_ULP_LAYOUT {'+','.join(str(x) for x in layout)+'}\n'
    text+='#define HCP_ULP_STATIC_BYTES '+str(used)+'U\n'
    text=text.replace('HCP_ULP_',args.macro_prefix+'_')
    if not args.header.exists() or args.header.read_text()!=text: args.header.write_text(text)
    print(f'Product ULP checked: static={used} stack={8160-used} '
          f'contract_sha256={hashlib.sha256(raw).hexdigest()} immutable_sha256={raw[64:96].hex()}')


if __name__=='__main__': main()
