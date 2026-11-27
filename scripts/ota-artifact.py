#!/usr/bin/env python3
"""Sign and verify a checked HomeKit build inside the pinned SDK; never flash or publish."""
import argparse
import hashlib
import json
import os
import re
import runpy
import struct
import subprocess
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
VERSIONS = runpy.run_path(str(Path(__file__).with_name('ota_version.py')))
parse_version = VERSIONS['parse_version']


def app_identity(channel, ulp=False):
    return struct.pack('<16s24s8sII8s', b'SMHCP-OTA-v1', b'atoms3_lite_a131',
                       channel.encode('ascii'), 1, int(ulp), bytes(8))


IDENTITY = app_identity('dev')
ULP_IDENTITY = app_identity('dev', ulp=True)

def sha(data):
    return hashlib.sha256(data).hexdigest()

def image_info(data):
    if len(data) < 352 or data[0] != 0xe9 or struct.unpack_from('<H', data, 12)[0] != 9:
        raise ValueError('not an ESP32-S3 application')
    if struct.unpack_from('<I', data, 32)[0] != 0xabcd5432:
        raise ValueError('wrong application descriptor')
    field = lambda a, b: data[a:b].split(b'\0', 1)[0].decode('ascii')
    project, version = field(0x50, 0x70), field(0x30, 0x50)
    _, channel = parse_version(version)
    if project != 'supramatic-hcp-esp32':
        raise ValueError('foreign project')
    identity = data[288:352]
    ulp_identity = app_identity(channel, ulp=True)
    if identity not in (app_identity(channel), ulp_identity):
        raise ValueError('wrong project board/channel/schema metadata')
    ulp = identity == ulp_identity
    caps = data[352:384]
    profile = None
    if len(caps) == 32 and caps[:16] == b'SMHCP-CAPS-v1' + bytes(3):
        number, schema, r0, r1 = struct.unpack_from('<IIII', caps, 16)
        if number not in (1, 2) or schema != (2 if ulp else 1) or r0 not in ((0, 1) if ulp else (0,)) or r1:
            raise ValueError('invalid feature profile or retention ABI')
        profile = {1: 'homekit', 2: 'homekit_matter'}[number]
    info = {'profile': profile, 'project': project, 'version': version, 'board': 'atoms3_lite_a131', 'channel': channel,
            'elf_sha256': data[0xb0:0xd0].hex()}
    if ulp:
        contract = data[384:512]
        if profile is None or len(contract) != 128 or contract[:8] != b'HCPULP1\0':
            raise ValueError('missing ULP capability or owner contract')
        schema, reserve, immutable, offset, size, report = struct.unpack_from('<6I', contract, 8)
        if schema != 1 or reserve != 8160 or not 0 < immutable <= offset < reserve - 1024 or \
                offset % 8 or not 0 < report < size or size % 8 or offset + size > reserve - 1024:
            raise ValueError('invalid ULP memory contract')
        if any(contract[i:i+32] == bytes(32) for i in (32, 64, 96)):
            raise ValueError('missing ULP code or ABI fingerprint')
        info.update(transport='ulp', rtc_schema=2, ulp_contract_sha256=sha(contract),
                    ota_enabled=False, hardware_validated=False, development_ota_trial=(r0 == 1))
    return info

def initial_otadata():
    data = bytearray(b'\xff' * 0x2000)
    struct.pack_into('<I', data, 0, 1)
    struct.pack_into('<I', data, 24, 2)  # ESP_OTA_IMG_VALID, ota_0 baseline
    struct.pack_into('<I', data, 28, zlib.crc32(data[:4], 0xffffffff))
    return bytes(data)

def check_fresh_build(build, profile):
    def ninja(*arguments, directory=build):
        return subprocess.run(['ninja', '-C', str(directory), *arguments],
                              check=True, capture_output=True, text=True).stdout

    def steps(output):
        return re.findall(r'(?m)^\[\d+/\d+\] (.+)$', output)

    dry = ninja('-n', '.bin_timestamp')
    if not steps(dry) and 'no work to do.' in dry:
        return
    config = build/'sdkconfig'
    ulp = config.is_file() and 'CONFIG_ULP_COPROC_ENABLED=y\n' in config.read_text()
    if ulp:
        # BUILD_ALWAYS propagates a predicted rebuild through the generated ULP
        # header/assembly. Admit only that known plan, independently clean inner
        # graphs and current real source/header/object/link inputs.
        allowed = {
            "Performing build step for 'ulp_hcp'", "No install step for 'ulp_hcp'", "Completed 'ulp_hcp'",
            'Generating ../../ulp_hcp.bin.S', 'Generating ulp_product_contract.h',
            'Generating ulp_candidate_contract.h',
            'Linking C static library esp-idf/main/libmain.a', 'Generating esp-idf/esp_system/ld/sections.ld',
            'Linking CXX executable supramatic-hcp-esp32.elf', 'Generating binary image from built executable'}
        if profile == 'homekit_matter':
            allowed.update({"Performing build step for 'chip_gn'", "No install step for 'chip_gn'", "Completed 'chip_gn'"})
        plan = steps(dry)
        for required in ("Performing build step for 'ulp_hcp'", "Completed 'ulp_hcp'",
                         'Linking CXX executable supramatic-hcp-esp32.elf',
                         'Generating binary image from built executable'):
            if plan.count(required) != 1: raise ValueError('unrecognized ULP build plan')
        for step in plan:
            obj = re.fullmatch(r'Building (CXX|ASM) object (esp-idf/main/CMakeFiles/__idf_main.dir/[^ ]+\.obj)', step)
            if obj:
                path = build/obj[2]
                if not path.is_file(): raise ValueError('missing ULP main object')
                stamp = path.stat().st_mtime_ns
                query = ninja('-t', 'query', obj[2]).splitlines()
                deps = ninja('-t', 'deps', obj[2]).splitlines()
                if obj[1] == 'CXX' and (not deps or '(VALID)' not in deps[0]):
                    raise ValueError('missing current compiler dependency record')
                files = []
                for line in query[2:]:
                    if not line.startswith('    '): break
                    if not line.strip().startswith('|| '): files.append(line.strip().removeprefix('| '))
                files += [line.strip() for line in deps[1:] if line.startswith('    ')]
                if not files: raise ValueError('empty ULP object dependency record')
                for item in files:
                    source = build/item
                    if not source.is_file() or source.stat().st_mtime_ns > stamp:
                        raise ValueError('stale ULP main object input: '+str(source))
            elif step not in allowed:
                raise ValueError('unexpected ULP build work; rebuild before signing: '+step)
        for directory, target in [(build/'esp-idf/main/ulp_hcp', 'build')] + (
                [(build/'esp-idf/chip', 'esp32')] if profile == 'homekit_matter' else []):
            inner = ninja('-n', target, directory=directory)
            if steps(inner) or 'no work to do.' not in inner:
                raise ValueError('ULP or CHIP graph is stale; rebuild before signing')
        check_link_inputs(build, ninja)
        return
    # The pinned SDK's BUILD_ALWAYS CHIP external project makes dry runs plan a
    # relink even when its own graph is clean. Accept only this exact five-step
    # plan, an independently clean CHIP graph, and an ELF newer than every real
    # linker input. Any compile/configure step or changed archive still fails.
    expected = ["Performing build step for 'chip_gn'", "No install step for 'chip_gn'",
                "Completed 'chip_gn'", 'Linking CXX executable supramatic-hcp-esp32.elf',
                'Generating binary image from built executable']
    if profile != 'homekit_matter' or steps(dry) != expected:
        raise ValueError('build is stale; run the documented SDK build wrapper before signing')
    inner = ninja('-n', 'esp32', directory=build/'esp-idf/chip')
    if steps(inner) or 'no work to do.' not in inner:
        raise ValueError('CHIP build is stale; rebuild before signing')
    check_link_inputs(build, ninja)


def check_link_inputs(build, ninja):
    query = ninja('-t', 'query', 'supramatic-hcp-esp32.elf').splitlines()
    if len(query) < 3 or query[0] != 'supramatic-hcp-esp32.elf:' or not query[1].startswith('  input: CXX_EXECUTABLE_LINKER'):
        raise ValueError('unrecognized linker graph; cannot establish build freshness')
    elf_time = (build/'supramatic-hcp-esp32.elf').stat().st_mtime_ns
    inputs = 0
    for line in query[2:]:
        if not line.startswith('    '):
            break  # query outputs are consumers, not linker inputs
        item = line.strip()
        if item.startswith('|| '):
            continue
        path = build/item.removeprefix('| ')
        if not path.is_file() or path.stat().st_mtime_ns > elf_time:
            raise ValueError(f'link input is missing or newer than ELF: {path}')
        inputs += 1
    if not inputs:
        raise ValueError('empty linker input graph')

def main():
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import padding, rsa
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--profile', choices=('homekit', 'homekit_matter'), default='homekit_matter')
    parser.add_argument('--build-dir', type=Path)
    parser.add_argument('--key', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    args = parser.parse_args()
    if args.key.resolve().is_relative_to(ROOT):
        parser.error('private signing key must be outside the source/build tree')
    build = (args.build_dir or ROOT/'build'/args.profile).resolve()
    subprocess.run(['python3', str(ROOT/'scripts/check-target-build.py'), args.profile, '--build-dir', str(build)], check=True)
    config = (build/'sdkconfig').read_text()
    if 'CONFIG_SECURE_BOOT_BUILD_SIGNED_BINARIES=y\n' in config:
        raise ValueError('implicit build-time signing is forbidden')
    check_fresh_build(build, args.profile)
    data = (build/'supramatic-hcp-esp32.bin').read_bytes()
    info = image_info(data)
    if info['profile'] != args.profile:
        raise ValueError('signed capability profile must match the selected build')
    ulp_report = None
    if info.get('transport') == 'ulp':
        ulp_report = json.loads((build/'ulp-contract.json').read_text())
        if ulp_report['contract_sha256'] != info['ulp_contract_sha256']:
            raise ValueError('OTA descriptor and actual ULP owner contract differ')
    subprocess.run(['python3', str(ROOT/'scripts/check-rtc-abi.py'), str(build/'supramatic-hcp-esp32.elf')], check=True)
    elf = (build/'supramatic-hcp-esp32.elf').read_bytes()
    if sha(elf) != info['elf_sha256']:
        raise ValueError('ELF does not match the application descriptor')
    key = serialization.load_pem_private_key(args.key.read_bytes(), password=None)
    if not isinstance(key, rsa.RSAPrivateKey) or key.key_size != 3072 or key.public_key().public_numbers().e != 65537:
        raise ValueError('expected a project RSA-3072 key with exponent 65537')
    public = key.public_key().public_bytes(serialization.Encoding.PEM, serialization.PublicFormat.SubjectPublicKeyInfo)
    if public != (ROOT/'security/ota-public-key.txt').read_bytes():
        raise ValueError('signing key does not match the project trust anchor')
    os.umask(0o077)
    output = args.output_dir.resolve()
    if not output.is_relative_to(ROOT):
        raise ValueError('artifact output must be inside this checkout')
    output.mkdir(parents=True, exist_ok=False)
    public_path = output/'signing-public-key.pem'
    public_path.write_bytes(public)
    signed = output/VERSIONS['app_filename'](info['version'])
    subprocess.run(['espsecure.py', 'sign_data', '--version', '2', '--keyfile', str(args.key),
                    '--output', str(signed), str(build/'supramatic-hcp-esp32.bin')], check=True)
    subprocess.run(['espsecure.py', 'verify_signature', '--version', '2', '--keyfile', str(public_path), str(signed)], check=True)
    verified = signed.read_bytes()
    if len(verified) > 0x380000 or image_info(verified) != info or not verified.startswith(data):
        raise ValueError('signed image exceeds slot or changed identity')
    if ulp_report:
        info['ulp_binary_sha256'] = ulp_report['ulp_sha256']
    initial = initial_otadata()
    (output/'ota-data-initial.bin').write_bytes(initial)
    info.update(schema=1, file=signed.name, bytes=len(verified), sha256=sha(verified), unsigned_sha256=sha(data),
                unsigned_bytes=len(data),
                public_key_sha256=sha(key.public_key().public_bytes(serialization.Encoding.DER, serialization.PublicFormat.SubjectPublicKeyInfo)),
                sdk_image=(ROOT/'esp-idf-toolchain.txt').read_text().strip(),
                bootloader_sha256=sha((build/'bootloader/bootloader.bin').read_bytes()),
                partition_table_sha256=sha((build/'partition_table/partition-table.bin').read_bytes()),
                dependency_lock_sha256=sha((ROOT/f'dependencies.lock.{args.profile}').read_bytes()),
                initial_otadata_sha256=sha(initial))
    info['profile'] = args.profile
    if args.profile == 'homekit_matter':
        info['matter_sdk_image'] = (ROOT/'esp-matter-toolchain.txt').read_text().strip()
    project = Path(json.loads((build/'project_description.json').read_text())['project_path'])
    paths = sorted([p for p in (project/'main').rglob('*') if p.is_file()] +
                   list((project/'profiles').glob('*/sdkconfig.defaults')) +
                   [project/'sdkconfig.defaults',project/'CMakeLists.txt',project/'version.txt'])
    fingerprint = hashlib.sha256()
    for path in paths:
        fingerprint.update(str(path.relative_to(project)).encode()+b'\0'+path.read_bytes()+b'\0')
    info['source_inputs_sha256'] = fingerprint.hexdigest()
    (output/'supramatic-hcp-esp32.elf').write_bytes(elf)
    (output/'bootloader.bin').write_bytes((build/'bootloader/bootloader.bin').read_bytes())
    (output/'partition-table.bin').write_bytes((build/'partition_table/partition-table.bin').read_bytes())
    if ulp_report:
        report = (json.dumps(ulp_report, indent=2) + '\n').encode()
        (output/'ulp-contract.json').write_bytes(report)
        info['ulp_report_sha256'] = sha(report)
        if 'resident_bridge' in ulp_report:
            (output/'ulp_hcp.bin').write_bytes((build/'esp-idf/main/ulp_resident.bin').read_bytes())
            (output/'ulp_candidate.bin').write_bytes((build/'esp-idf/main/ulp_hcp/ulp_hcp.bin').read_bytes())
        else:
            (output/'ulp_hcp.bin').write_bytes((build/'esp-idf/main/ulp_hcp/ulp_hcp.bin').read_bytes())
    manifest = (json.dumps(info, indent=2) + '\n').encode()
    (output/'ota-artifact.sig').write_bytes(key.sign(
        manifest, padding.PSS(mgf=padding.MGF1(hashes.SHA256()), salt_length=32),
        hashes.SHA256()))
    (output/'ota-artifact.json').write_bytes(manifest)
    print(json.dumps(info, indent=2))

if __name__ == '__main__':
    main()
