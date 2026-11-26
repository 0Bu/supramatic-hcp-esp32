"""Negative controls for A/B and flash evidence. No USB or live flash access."""
import copy
import importlib.util
from pathlib import Path
import unittest
from test_ulp_runner import MAC, MANIFEST, row, runner

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("handoff", ROOT / "scripts/prepare-ulp-handoff.py")
handoff = importlib.util.module_from_spec(spec)
spec.loader.exec_module(handoff)


def pair():
    a = dict(MANIFEST, owner_schema=2, generation=1, version="0.0.2-ulp-poc",
             owner_contract_sha256="c" * 64, ulp_sha256="d" * 64, ulp_bytes=3044,
             guard_address=0x50001800, guard_bytes=1172, source_inputs_sha256="e" * 64,
             board="atoms3_lite_a131")
    return a, dict(a, generation=2, version="0.0.3-ulp-poc", elf_sha256="b" * 64)


def flash_rows():
    def sample(n, **kwargs):
        return dict(row(), hcp_enabled=1, status_replies=n, polls=n, replies=n, broadcasts=n,
                    rx_bytes=n * 21, samples=n * 100, **kwargs)
    before = [sample(200), sample(350)]
    after = []
    total = 0x80000 * 8
    for index, event in enumerate(("scratch_prepared", "scratch_started", "scratch_progress", "scratch_pass")):
        done = total if index == 3 else (4096 if index == 2 else 0)
        p = dict(nonce=17, state=3 if index == 3 else (2 if index == 2 else 1),
                 written=done, verified=done, erased=done, restored=int(index == 3))
        r = sample(400 + index * 100, scratch=p)
        r["event"] = event
        after.append(r)
    return before, after


class HandoffEvidence(unittest.TestCase):
    def test_ownership_identity_is_additional_to_firmware_identity(self):
        a, _ = pair()
        r = dict(row(), owner_schema=2, generation=1, contract="c" * 64, owner_ready=True)
        self.assertTrue(runner.identity(r, a, MAC))
        for key, value in dict(owner_schema=1, generation=2, contract="f" * 64,
                               owner_ready=False, elf="b" * 64, snapshot_ok=False).items():
            self.assertFalse(runner.identity(dict(r, **{key: value}), a, MAC))

    def test_different_main_images_require_same_exact_owner_contract(self):
        a, b = pair()
        self.assertTrue(handoff.compatible(a, b))
        for key, value in dict(generation=1, elf_sha256=a["elf_sha256"], ulp_sha256="f" * 64,
                               owner_contract_sha256="f" * 64, guard_bytes=0,
                               source_inputs_sha256="f" * 64).items():
            self.assertFalse(handoff.compatible(a, dict(b, **{key: value})))

    def test_retained_handoff_requires_exact_prepared_snapshot_and_nonce(self):
        a, b = pair()
        before = dict(magic=0x554c5031, cookie=19, entries=1, samples=1000, rtc_ticks=10000,
                      max_rtc_gap=93, pin_faults=0, stack_faults=0, hcp_enabled=0)
        after = dict(before, samples=100000, rtc_ticks=120 * 136000)
        prepared = dict(handoff_nonce=17, prepared_snapshot=before)
        proof = dict(nonce=17, pending=0, **{"pass": 1}, generation=2,
                     **{"from": a["elf_sha256"], "to": b["elf_sha256"]}, before=before, after=after)
        r = dict(row(), elf=b["elf_sha256"], owner_schema=2, generation=2,
                 contract="c" * 64, owner_ready=True, reset_reason=11, max_rtc_gap=93, handoff=proof)
        self.assertTrue(handoff.handoff_result(r, prepared, a, b, MAC))
        for key, value in dict(nonce=18, pending=1, **{"pass": 0}, generation=1, to="f" * 64).items():
            bad = dict(r, handoff=dict(proof, **{key: value}))
            self.assertFalse(handoff.handoff_result(bad, prepared, a, b, MAC))
        for key, value in dict(entries=2, max_rtc_gap=273, rtc_ticks=180 * 136000 + 10000,
                               cookie=20, samples=1000, hcp_enabled=1).items():
            bad = dict(r, handoff=dict(proof, after=dict(after, **{key: value})))
            self.assertFalse(handoff.handoff_result(bad, prepared, a, b, MAC))

    def test_flash_proof_rejects_partial_writes_reboot_bus_gap_and_false_restoration(self):
        before, after = flash_rows()
        self.assertTrue(runner.scratch_continuity(before, after, MANIFEST, MAC, 17))
        self.assertFalse(runner.scratch_continuity(before, after, MANIFEST, MAC, 18))
        for key, value in dict(written=4096, verified=4096, erased=4096, restored=0, state=4).items():
            bad = copy.deepcopy(after)
            bad[-1]["scratch"][key] = value
            self.assertFalse(runner.scratch_continuity(before, bad, MANIFEST, MAC, 17))
        for key, value in dict(event="boot", gap_epoch=1, hcp_max_gap_ticks=1000,
                               rx_timing_errors=1, cookie=20).items():
            bad = copy.deepcopy(after)
            bad[2][key] = value
            self.assertFalse(runner.scratch_continuity(before, bad, MANIFEST, MAC, 17))


if __name__ == "__main__":
    unittest.main()
