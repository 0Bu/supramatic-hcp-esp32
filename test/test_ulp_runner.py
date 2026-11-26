"""False-positive controls for hardware evidence classification; no serial I/O."""
import copy
import contextlib
import struct
import io
import json
import sys
import tempfile
import types
import importlib.util
from pathlib import Path
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("ulp_runner", ROOT / "scripts/run-ulp-poc.py")
runner = importlib.util.module_from_spec(spec)
spec.loader.exec_module(runner)
check_spec = importlib.util.spec_from_file_location("ulp_checker", ROOT / "scripts/check-ulp-poc.py")
checker = importlib.util.module_from_spec(check_spec)
check_spec.loader.exec_module(checker)
STARTUP_PREFIX = bytes.fromhex("023031323341424344030a")
SAMPLE_STARTUP = (STARTUP_PREFIX + b"\x01" * 8).hex()
MAC = "02:00:00:00:00:01"
MANIFEST = {"elf_sha256": "a" * 64}


def row():
    return dict(schema=1, event="sample", board="atoms3_lite_a131", mac=MAC,
                elf="a" * 64, ota_enabled=False, snapshot_ok=True, cookie=19, reset_reason=3,
                entries=1, completed=0, failures=0, max_rtc_gap=80, gap_limit=272,
                hcp_enabled=0, samples=100, polls=0, broadcasts=0, replies=0, rx_bytes=0,
                hcp_max_gap_ticks=500, gap_epoch=0, status_replies=0, rtu_started=1, startup_frames=1,
                startup_integrity_verified=False, first_startup_hex=SAMPLE_STARTUP,
                timing_measurement="post_io",
                first_startup_modbus_residue=48127,
                bit_cycles=323, first_startup_rx=dict(bytes=19,captured=19,frame_index=1,
                    rtu_before=0,bit_cycles=323,gap_cycles=32539,
                    classified_cycle=18*4000+11*323+32539,
                    starts=[i*4000 for i in range(19)]),
                **{k: 0 for k in runner.ERROR_FIELDS})


def passes():
    return [dict(row(), event="restart_pass", completed=i) for i in range(1, 6)]


def retained_proof():
    result = []
    for index in range(1,6):
        before = dict(magic=0x554c5031,cookie=19,entries=1,samples=index*1000,
                      rtc_ticks=index*100000,max_rtc_gap=80,pin_faults=0,stack_faults=0,hcp_enabled=0)
        after = dict(before,samples=before['samples']+500,rtc_ticks=before['rtc_ticks']+50000)
        receipt = dict(nonce=0x12345678,index=index,reset_reason=3,pass_=1,before=before,after=after)
        receipt['pass']=receipt.pop('pass_')
        result.append(dict(row(),event='restart_receipt',completed=5,restart_receipt_schema=1,
                           trial_nonce=0x12345678,receipt_sealed=True,restart_receipt=receipt))
    return result


class Evidence(unittest.TestCase):
    def test_recovery_reads_same_proof_without_restarting(self):
        proof=retained_proof();nonce=0x12345678
        initial=dict(proof[-1],event='sample',phase=2,reset_reason=11)
        del initial['restart_receipt']
        manifest=dict(MANIFEST,board='atoms3_lite_a131',ota_enabled=False,
                      signature_verified=True,restart_receipt_schema=1)
        class FakeSerial:
            def __init__(self,**kwargs):
                self.lines=[initial];self.writes=[];self.closed=False;self.opened=False
                self.dtr=self.rts=None
            def open(self):self.opened=True
            def close(self):self.closed=True
            def reset_input_buffer(self):pass
            def write(self,data):
                self.writes.append(data)
                if data!=b'proof\n':raise AssertionError('Recovery must not start another reset sequence')
                self.lines += proof+[dict(initial,event='proof_end')]
            def readline(self):
                return ('ULP_POC '+json.dumps(self.lines.pop(0))+'\n').encode() if self.lines else b''
        device=FakeSerial()
        serial=types.ModuleType('serial');serial.Serial=lambda **kwargs:device
        serial_tools=types.ModuleType('serial.tools')
        ports=types.SimpleNamespace(comports=lambda:[types.SimpleNamespace(device='/dev/test',
                   serial_number=MAC,vid=0x303a,pid=0x1001)])
        serial_tools.list_ports=ports
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory);artifact=root/'artifact.json';source=root/'observation.json';out=root/'readout.json'
            artifact.write_text(json.dumps(manifest))
            old=dict(mac=MAC,artifact=manifest,trial_nonce=nonce,rows=proof[:3],
                     survival_pass=False,failure='TimeoutError: USB observation unavailable')
            source.write_text(json.dumps(old));before=source.read_bytes()
            argv=['runner','--port','/dev/test','--mac',MAC,'--artifact',str(artifact),
                  '--output',str(out),'--mode','survival','--resume-proof-from',str(source)]
            with mock.patch.dict(sys.modules,{'serial':serial,'serial.tools':serial_tools}), \
                 mock.patch.object(sys,'argv',argv),contextlib.redirect_stdout(io.StringIO()):
                runner.main()
            result=json.loads(out.read_text())
            self.assertTrue(result['survival_pass'])
            self.assertTrue(result['proof_readout_only'])
            self.assertEqual(result['transport_observation_failure'],old['failure'])
            self.assertEqual(source.read_bytes(),before)
            self.assertEqual(device.writes,[b'proof\n'])
            self.assertTrue(device.opened and device.closed)
            self.assertIs(device.dtr,False);self.assertIs(device.rts,False)

    def test_all_five_retained_receipts_are_required(self):
        proof=retained_proof();nonce=0x12345678
        self.assertTrue(runner.survival_receipts(proof,MANIFEST,MAC,nonce))
        # A current USB reset is not a recorded planned reset or a waiver.
        recovered=[dict(r,reset_reason=11) for r in proof]
        self.assertTrue(runner.survival_receipts(recovered,MANIFEST,MAC,nonce))
        self.assertFalse(runner.survival_receipts(proof[:3],MANIFEST,MAC,nonce))
        self.assertFalse(runner.survival_receipts([dict(row(),completed=5)],MANIFEST,MAC,nonce))
        self.assertFalse(runner.survival_receipts(proof,MANIFEST,MAC,nonce+1))
        self.assertFalse(runner.survival_receipts(proof,MANIFEST,MAC,0))
        self.assertTrue(runner.survival_receipts(proof+copy.deepcopy(proof),MANIFEST,MAC,nonce))
        for field,value in dict(reset_reason=11,index=2,nonce=1,pass_=0).items():
            bad=copy.deepcopy(proof);bad[3]['restart_receipt']['pass' if field=='pass_' else field]=value
            self.assertFalse(runner.survival_receipts(bad,MANIFEST,MAC,nonce))
        for field,value in dict(entries=2,max_rtc_gap=273,pin_faults=1,stack_faults=1,
                                samples=4000,rtc_ticks=400000,hcp_enabled=1,cookie=20,magic=0).items():
            bad=copy.deepcopy(proof);bad[3]['restart_receipt']['after'][field]=value
            self.assertFalse(runner.survival_receipts(bad,MANIFEST,MAC,nonce))
        for field,value in dict(receipt_sealed=False,trial_nonce=1,entries=2,cookie=20,
                                completed=4,failures=1,max_rtc_gap=273).items():
            bad=copy.deepcopy(proof);bad[-1][field]=value
            self.assertFalse(runner.survival_receipts(bad,MANIFEST,MAC,nonce))
        conflict=copy.deepcopy(proof[3]);conflict['restart_receipt']['after']['samples']+=1
        self.assertFalse(runner.survival_receipts(proof+[conflict],MANIFEST,MAC,nonce))
        bad=copy.deepcopy(proof);bad[3]['restart_receipt']['before']['samples']=3500
        self.assertFalse(runner.survival_receipts(bad,MANIFEST,MAC,nonce))

    def test_actual_gpio_deadline_window_contract(self):
        # RDCYCLE; SUB; BLTZ -8; SW/LW at offset zero; RDCYCLE; SUB.
        words = [0xc00027f3,0x40c785b3,0xfe054ce3,0x00b62023,0xc00027f3,0x40c785b3]
        checker.check_io_sequence(struct.pack('<6I',*words),True)
        words[3]=0x00062583
        checker.check_io_sequence(struct.pack('<6I',*words),False)
        with self.assertRaises(ValueError):
            checker.check_io_sequence(struct.pack('<6I',*words),True)
        with self.assertRaises(ValueError):
            checker.check_io_sequence(struct.pack('<6I',*words)+bytes(4),False)
        for index in range(6):
            changed=words.copy();changed[index]=0x0000006f  # JAL is forbidden here.
            with self.assertRaises(ValueError):
                checker.check_io_sequence(struct.pack('<6I',*changed),False)

    def test_rejects_trapping_fence_in_actual_instruction_stream(self):
        checker.check_riscv_instructions(bytes.fromhex("0100732500c0"))  # C.NOP; RDCYCLE
        with self.assertRaises(ValueError):
            checker.check_riscv_instructions(bytes.fromhex("01000f003003"))
        with self.assertRaises(ValueError):
            checker.check_riscv_instructions(bytes.fromhex("7300"))

    def test_five_restarts_required(self):
        self.assertTrue(runner.survival(passes(), MANIFEST, MAC))
        self.assertFalse(runner.survival(passes()[:4], MANIFEST, MAC))
        self.assertFalse(runner.survival(passes() + passes(), MANIFEST, MAC))

    def test_reset_stall_fault_and_identity_rejection(self):
        changes = dict(entries=2, cookie=20, reset_reason=11, max_rtc_gap=273,
                       pin_faults=1, stack_faults=1, failures=1, snapshot_ok=False,
                       ota_enabled=True, hcp_enabled=1, elf="b"*64,
                       mac="02:00:00:00:00:02", gap_limit=0)
        for key, value in changes.items():
            with self.subTest(field=key):
                p = passes();p[2][key] = value
                self.assertFalse(runner.survival(p, MANIFEST, MAC))
        self.assertFalse(runner.survival(passes() + [dict(row(), event="restart_fail")], MANIFEST, MAC))

    def test_hcp_needs_progress_and_no_faults(self):
        a = dict(row(), hcp_enabled=1)
        b = dict(a, samples=300, polls=200, replies=200, broadcasts=200, rx_bytes=8000, status_replies=200)
        self.assertTrue(runner.hcp_progress([a, b], MANIFEST, MAC))
        self.assertFalse(runner.hcp_progress([a, a], MANIFEST, MAC))
        for key in runner.ERROR_FIELDS:
            bad = copy.deepcopy(b);bad[key] = 1
            self.assertFalse(runner.hcp_progress([a, bad], MANIFEST, MAC))
        self.assertFalse(runner.hcp_progress([a, b, a], MANIFEST, MAC))
        self.assertFalse(runner.hcp_progress([a, dict(b, cookie=20)], MANIFEST, MAC))
        self.assertFalse(runner.hcp_progress([a, dict(b, entries=2)], MANIFEST, MAC))
        self.assertTrue(runner.hcp_progress([dict(a, rx_diag=1), dict(b, rx_diag=1)], MANIFEST, MAC))
        for fault in (2,4,8,16,32,64):
            self.assertFalse(runner.hcp_progress([a, dict(b, rx_diag=fault)], MANIFEST, MAC))
        self.assertFalse(runner.hcp_progress([a,dict(b,timing_measurement="pre_io")],MANIFEST,MAC))

    def test_restart_requires_receipt_and_bounded_independent_gap(self):
        a = dict(row(), hcp_enabled=1)
        b = dict(a, samples=300, polls=200, replies=200, broadcasts=200, rx_bytes=8000, status_replies=200)
        c = dict(b, event="hcp_rebooting")
        d = dict(b, event="boot", samples=500, polls=400, replies=400, broadcasts=400,
                 rx_bytes=16000, status_replies=400, hcp_max_gap_ticks=600)
        self.assertTrue(runner.hcp_restart([a, b], [c, d], MANIFEST, MAC))
        self.assertFalse(runner.hcp_restart([a, b], [d], MANIFEST, MAC))
        self.assertFalse(runner.hcp_restart([a, b], [c, dict(d, reset_reason=11)], MANIFEST, MAC))
        self.assertFalse(runner.hcp_restart([a, b], [c, dict(d, hcp_max_gap_ticks=10000)], MANIFEST, MAC))
        self.assertFalse(runner.hcp_restart([a, b], [c, dict(c, event="boot")], MANIFEST, MAC))
        self.assertFalse(runner.hcp_restart([a, b], [c, dict(d, gap_epoch=1)], MANIFEST, MAC))
        self.assertFalse(runner.hcp_restart([a, b], [c, dict(d, startup_frames=2)], MANIFEST, MAC))
        self.assertFalse(runner.hcp_restart([a, b], [c, dict(d, rtu_started=0)], MANIFEST, MAC))

    def test_scan_wait_cannot_inflate_restart_budget(self):
        a = dict(row(), hcp_enabled=1, hcp_max_gap_ticks=2091142)
        b = dict(a, gap_epoch=1, hcp_max_gap_ticks=0)
        c = dict(b, samples=300, polls=200, replies=200, broadcasts=200, rx_bytes=8000,
                 status_replies=200, hcp_max_gap_ticks=500)
        self.assertEqual(runner.restart_baseline([a, b, c]), (1,500))
        self.assertIsNone(runner.restart_baseline([a, dict(b, status_replies=20)]))
        d = dict(c, event="hcp_rebooting")
        e = dict(c, event="boot", samples=500, polls=400, replies=400, broadcasts=400,
                 rx_bytes=16000, status_replies=400, hcp_max_gap_ticks=10000)
        self.assertFalse(runner.hcp_restart([a,b,c], [d,e], MANIFEST, MAC))
        self.assertTrue(runner.hcp_restart([a,b,c], [d,dict(e,hcp_max_gap_ticks=600)], MANIFEST, MAC))

    def test_startup_quarantine_must_not_reopen(self):
        a = dict(row(), hcp_enabled=1, rtu_started=0, startup_frames=0)
        b = dict(a, rtu_started=1, startup_frames=1, samples=300, polls=200, replies=200,
                 broadcasts=200, rx_bytes=8000, status_replies=200)
        self.assertTrue(runner.hcp_progress([a,b], MANIFEST, MAC))
        self.assertFalse(runner.hcp_progress([a,b,dict(b,rtu_started=0)], MANIFEST, MAC))
        self.assertFalse(runner.hcp_progress([a,b,dict(b,startup_frames=2)], MANIFEST, MAC))
        self.assertFalse(runner.hcp_progress([a,b,dict(b,startup_frames=0)], MANIFEST, MAC))
        for change in (dict(first_startup_hex="00"), dict(first_startup_modbus_residue=0),
                       dict(startup_integrity_verified=True), dict(startup_frames=2)):
            self.assertFalse(runner.hcp_progress([a,dict(b,**change)], MANIFEST, MAC))
        self.assertIsNone(runner.restart_baseline([dict(b,rtu_started=0)]))

    def test_captured_preamble_lengths_and_timing(self):
        starts = [100_000 + i * 4_000 for i in range(28)]
        raw = "023031323341424344030a" + "01"*17
        t = dict(bytes=28,captured=28,frame_index=1,rtu_before=0,bit_cycles=323,
                 gap_cycles=32539,classified_cycle=starts[-1]+11*323+32539,starts=starts)
        r = dict(row(),first_startup_hex=raw,first_startup_modbus_residue=53887,first_startup_rx=t)
        self.assertTrue(runner.startup_trace(r))
        self.assertEqual(runner.modbus_residue(bytes.fromhex(SAMPLE_STARTUP)),48127)
        self.assertEqual(runner.modbus_residue(bytes.fromhex(SAMPLE_STARTUP+"01")),32826)
        for n in (12,19,20,28,32,33,256):
            data = STARTUP_PREFIX + b"\x01"*(n-11)
            edges = [(0xfffff000+i*4000)&0xffffffff for i in range(min(n,32))]
            timing = dict(t,bytes=n,captured=len(edges),starts=edges,
                          classified_cycle=(0xfffff000+(n-1)*4000+11*323+32539)&0xffffffff)
            candidate = dict(r,first_startup_hex=data.hex(),
                             first_startup_modbus_residue=runner.modbus_residue(data),
                             first_startup_rx=timing)
            self.assertTrue(runner.startup_trace(candidate))
        for change in (dict(frame_index=2),dict(rtu_before=1),dict(bytes=29),dict(captured=27),
                       dict(bit_cycles=200),dict(gap_cycles=100),dict(starts=[]),
                       dict(starts=[starts[0]]*28),dict(classified_cycle=starts[-1]+11*323)):
            self.assertFalse(runner.startup_trace(dict(r,first_startup_rx=dict(t,**change))))
        self.assertFalse(runner.startup_trace(dict(r,first_startup_rx=None)))
        self.assertFalse(runner.startup_trace(dict(r,first_startup_hex=raw[:-2]+"02")))
        self.assertFalse(runner.startup_trace(dict(r,first_startup_hex="zz")))
        self.assertFalse(runner.startup_trace(dict(r,first_startup_modbus_residue=0)))
        changed = copy.deepcopy(r);changed['first_startup_rx']['starts']=[v+1 for v in starts]
        changed['first_startup_rx']['classified_cycle']+=1
        self.assertTrue(runner.startup_trace(changed))
        a = dict(r,hcp_enabled=1)
        b = dict(changed,hcp_enabled=1,samples=300,polls=200,replies=200,broadcasts=200,
                 rx_bytes=8000,status_replies=200)
        self.assertFalse(runner.hcp_progress([a,b],MANIFEST,MAC))


if __name__ == "__main__":
    unittest.main()
