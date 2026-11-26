# SPDX-License-Identifier: AGPL-3.0-only
import hashlib
from pathlib import Path
import runpy
import tempfile
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
symbolize = runpy.run_path(str(ROOT / "scripts/symbolize-crash.py"))["symbolize"]


class CrashSymbolizerTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        data = b"synthetic ELF fixture"
        self.elf = Path(folder.name) / "supramatic-hcp-esp32.elf"
        self.elf.write_bytes(data)
        self.report = {
            "schema": 1,
            "elf_sha256": "a" * 64,
            "reset_reason": "power_on",
            "crash": {"status": "valid", "build_match": "foreign", "elf_sha256": hashlib.sha256(data).hexdigest(),
                      "pc": 0x42001000, "backtrace": [0x42001000, 0x42002000]},
        }
        runner = patch("subprocess.run")
        self.addCleanup(runner.stop)
        self.run = runner.start()

    def test_resolves_only_with_stored_dump_elf(self):
        symbolize(self.report, self.elf, "addr2line-test")
        self.run.assert_called_once_with([
            "addr2line-test", "-a", "-f", "-C", "-i", "-e", str(self.elf), "0x42001000", "0x42002000",
        ], check=True)

    def test_rejects_mismatched_or_incomplete_identity(self):
        for digest, error in (("b" * 64, "does not match"), ("123abcd00", "complete ELF SHA-256"),
                              ("0" * 64, "complete ELF SHA-256")):
            with self.subTest(digest=digest), self.assertRaisesRegex(ValueError, error):
                self.report["crash"]["elf_sha256"] = digest
                symbolize(self.report, self.elf, "addr2line-test")
        self.run.assert_not_called()

    def test_rejects_invalid_address_metadata(self):
        self.report["crash"]["backtrace"] = [True]
        with self.assertRaisesRegex(ValueError, "invalid addresses"):
            symbolize(self.report, self.elf, "addr2line-test")
        self.run.assert_not_called()
