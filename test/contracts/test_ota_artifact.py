"""Host-side metadata rejection; native RSA/SDK and USB evidence are separate."""
import importlib.util
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('ota_artifact', ROOT/'scripts/ota-artifact.py')
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)

class OtaArtifact(unittest.TestCase):
    def test_ulp_freshness_checks_compiler_dependencies_despite_always_build_plan(self):
        with tempfile.TemporaryDirectory() as directory:
            build = Path(directory)
            (build/'sdkconfig').write_text('CONFIG_ULP_COPROC_ENABLED=y\n')
            obj = 'esp-idf/main/CMakeFiles/__idf_main.dir/hcp_ulp.cpp.obj'
            (build/obj).parent.mkdir(parents=True)
            for name in (obj, 'source.cpp', 'header.hpp', 'libmain.a', 'supramatic-hcp-esp32.elf'):
                (build/name).write_bytes(b'x')
                os.utime(build/name, ns=(1000,1000))
            plan = '\n'.join(f'[{i}/6] {s}' for i,s in enumerate([
                "Performing build step for 'ulp_hcp'", "No install step for 'ulp_hcp'", "Completed 'ulp_hcp'",
                'Building CXX object '+obj, 'Linking CXX executable supramatic-hcp-esp32.elf',
                'Generating binary image from built executable'], 1))
            query = obj+':\n  input: CXX_COMPILER\n    source.cpp\n  outputs:\n    libmain.a\n'
            deps = obj+': #deps 2, deps mtime 1000 (VALID)\n    source.cpp\n    header.hpp\n'
            link = 'supramatic-hcp-esp32.elf:\n  input: CXX_EXECUTABLE_LINKER\n    libmain.a\n  outputs:\n    .bin_timestamp\n'
            def verify(inner='ninja: no work to do.\n', outer=plan):
                def run(command, **kwargs):
                    if '-n' in command: text = inner if str(build/'esp-idf/main/ulp_hcp') in command else outer
                    elif 'deps' in command: text = deps
                    else: text = link if command[-1] == 'supramatic-hcp-esp32.elf' else query
                    return subprocess.CompletedProcess(command,0,stdout=text)
                with patch.object(module.subprocess,'run',side_effect=run): module.check_fresh_build(build,'homekit')
            verify()
            for inner in ('[1/1] Building CXX object engine.cpp', '[0/1] Re-running CMake\nninja: no work to do.'):
                with self.assertRaises(ValueError): verify(inner=inner)
            for outer in (plan+'\n[7/7] Building C object esp-idf/other/changed.c.obj', '', plan.replace("Completed 'ulp_hcp'", 'Re-running CMake')):
                with self.assertRaises(ValueError): verify(outer=outer)
            os.utime(build/'header.hpp',ns=(2000,2000))
            with self.assertRaises(ValueError): verify()
            (build/'header.hpp').unlink()
            with self.assertRaises(ValueError): verify()

    def test_matter_always_build_step_requires_clean_inner_graph_and_current_link_inputs(self):
        plan = '\n'.join(f'[{i}/5] {text}' for i,text in enumerate([
            "Performing build step for 'chip_gn'", "No install step for 'chip_gn'",
            "Completed 'chip_gn'", 'Linking CXX executable supramatic-hcp-esp32.elf',
            'Generating binary image from built executable'],1))
        with tempfile.TemporaryDirectory() as directory:
            build = Path(directory)
            archive, elf = build/'libmain.a', build/'supramatic-hcp-esp32.elf'
            archive.write_bytes(b'archive'); elf.write_bytes(b'elf')
            os.utime(archive, ns=(1000,1000)); os.utime(elf, ns=(2000,2000))
            query = ('supramatic-hcp-esp32.elf:\n  input: CXX_EXECUTABLE_LINKER__project_\n'
                     '    | libmain.a\n    || order-only-phony\n  outputs:\n    .bin_timestamp\n')
            def verify(profile='homekit_matter', outer=plan, inner='ninja: no work to do.\n'):
                results = [subprocess.CompletedProcess([],0,stdout=s) for s in (outer,inner,query)]
                with patch.object(module.subprocess,'run',side_effect=results):
                    module.check_fresh_build(build,profile)
            verify()
            for outer in (plan+'\n[6/6] Building CXX object main.cpp.o',
                          plan.replace("Completed 'chip_gn'",'Re-running CMake')):
                with self.assertRaises(ValueError): verify(outer=outer)
            with self.assertRaises(ValueError): verify(profile='homekit')
            for inner in ('[1/1] c++ chip.cpp.o', '[0/1] Regenerating ninja files\nninja: no work to do.'):
                with self.assertRaises(ValueError): verify(inner=inner)
            os.utime(archive,ns=(3000,3000))
            with self.assertRaises(ValueError): verify()
            archive.unlink()
            with self.assertRaises(ValueError): verify()

    def test_native_freshness_still_requires_an_empty_build_plan(self):
        for output, accepted in [('ninja: no work to do.',True),
                                 ('[1/1] Linking CXX executable supramatic-hcp-esp32.elf',False)]:
            with patch.object(module.subprocess,'run',return_value=subprocess.CompletedProcess([],0,stdout=output)):
                if accepted: module.check_fresh_build(Path('/unused'),'homekit')
                else:
                    with self.assertRaises(ValueError): module.check_fresh_build(Path('/unused'),'homekit')

    def image(self):
        data=bytearray(8192)
        data[0]=0xe9
        struct.pack_into('<H',data,12,9)
        struct.pack_into('<I',data,32,0xabcd5432)
        data[0x30:0x30+10]=b'0.2.20-dev'
        data[0x50:0x50+20]=b'supramatic-hcp-esp32'
        data[288:352]=module.IDENTITY
        return data
    def test_signed_identity_fields_are_not_optional(self):
        data=self.image()
        self.assertEqual(module.image_info(data)['version'],'0.2.20-dev')
        for offset in (0,12,32,0x50,288,304,328,336,340,351):
            bad=bytearray(data);bad[offset]^=1
            with self.subTest(offset=offset),self.assertRaises(ValueError):module.image_info(bad)
    def test_unsupported_versions_and_channels_are_rejected(self):
        for version in ('0.2.20','0.2.20-stable','00.2.20-dev','0.2.65536-dev','-1.2.3-dev'):
            data=self.image();data[0x30:0x50]=bytes(32);data[0x30:0x30+len(version)]=version.encode()
            with self.subTest(version=version),self.assertRaises(ValueError):module.image_info(data)
    def test_stable_identity_requires_a_canonical_matching_stable_version(self):
        data = self.image()
        data[0x30:0x50] = b"0.7.59" + bytes(26)
        data[288:352] = module.app_identity("stable")
        info = module.image_info(data)
        self.assertEqual((info["version"], info["channel"]), ("0.7.59", "stable"))
        data[335] ^= 1
        with self.assertRaises(ValueError):
            module.image_info(data)
        data[335] ^= 1
        data[0x30:0x50] = b"0.7.59-dev" + bytes(22)
        with self.assertRaises(ValueError):
            module.image_info(data)

    def test_truncated_metadata_is_rejected(self):
        with self.assertRaises(ValueError):module.image_info(self.image()[:351])

    def test_sign_ota_rejects_relative_and_in_repo_keys(self):
        script = ROOT / 'scripts/sign-ota.sh'
        in_repo = ROOT / 'README.md'
        for key_arg in ('relative-key.pem', str(in_repo)):
            res = subprocess.run(['bash', str(script), key_arg, 'dist/ota/test'],
                                 cwd=ROOT, capture_output=True, text=True)
            self.assertNotEqual(res.returncode, 0)

    def test_verify_ota_artifact_handles_user_errors_cleanly(self):
        script = ROOT / 'scripts/verify-ota-artifact.py'
        res = subprocess.run(['python3', str(script), '/tmp'],
                             cwd=ROOT, capture_output=True, text=True)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn('OTA verification failed:', res.stderr)
        self.assertNotIn('Traceback', res.stderr)

    def test_ulp_requires_distinct_retention_and_complete_code_identity(self):
        data = self.image()
        data[288:352] = module.ULP_IDENTITY
        data[352:384] = struct.pack('<16s4I', b'SMHCP-CAPS-v1', 2, 2, 0, 0)
        data[384:512] = struct.pack('<8s6I', b'HCPULP1', 1, 8160, 6000, 6200, 552, 104) + bytes([1])*96
        info = module.image_info(data)
        self.assertEqual(info['transport'], 'ulp')
        self.assertFalse(info['ota_enabled'])
        self.assertFalse(info['development_ota_trial'])
        trial = bytearray(data)
        struct.pack_into('<I', trial, 376, 1)
        self.assertTrue(module.image_info(trial)['development_ota_trial'])
        for invalid in (2, 0xffffffff):
            struct.pack_into('<I', trial, 376, invalid)
            with self.assertRaises(ValueError): module.image_info(trial)
        for offset in (340, 372, 384, 392, 396, 400, 404, 408, 412):
            bad = bytearray(data)
            if offset >= 392: bad[offset:offset+4] = bytes(4)
            else: bad[offset] ^= 1
            with self.subTest(offset=offset), self.assertRaises(ValueError): module.image_info(bad)
        for at in (416, 448, 480):
            bad = bytearray(data); bad[at:at+32] = bytes(32)
            with self.assertRaises(ValueError): module.image_info(bad)
        with self.assertRaises(ValueError): module.image_info(data[:511])
