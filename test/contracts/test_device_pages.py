"""The home-network UI embeds qrcode-generator 2.0.4 unchanged and keeps its license."""
import hashlib
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
# npm qrcode-generator@2.0.4 dist/qrcode.mjs; the tarball integrity is in the license file.
QR_LIBRARY_SHA256 = "ea91d7118a5395289170da848b7c6758b996163bfbccf312591ab65a4911b7c0"
BEGIN = "// BEGIN qrcode-generator 2.0.4 dist/qrcode.mjs (MIT, unchanged; see LICENSES/qrcode-generator-MIT.txt)\n"
END = "// END qrcode-generator 2.0.4\n"


class DevicePageTests(unittest.TestCase):
    def test_ui_embeds_the_unchanged_qr_library_with_its_license(self):
        html = (ROOT / "main/www/ui.html").read_text(encoding="utf-8")
        self.assertEqual(html.count(BEGIN), 1)
        self.assertEqual(html.count(END), 1)
        library = html[html.index(BEGIN) + len(BEGIN):html.index(END)]
        self.assertEqual(hashlib.sha256(library.encode("utf-8")).hexdigest(), QR_LIBRARY_SHA256)
        self.assertIn("Copyright (c) 2009 Kazuhiko Arase", library)
        license_text = (ROOT / "LICENSES/qrcode-generator-MIT.txt").read_text(encoding="utf-8")
        self.assertIn("qrcode-generator 2.0.4", license_text)
        self.assertIn("MIT License", license_text)
        # Only the page's own module script follows; the library is the sole embedded third-party code.
        self.assertEqual(html.count('<script type="module">'), 1)


if __name__ == "__main__":
    unittest.main()
