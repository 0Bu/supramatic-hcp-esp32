"""Profile default inheritance: the hybrid build must never lose the native OTA contract."""

import re
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[2]
PROFILES = ("bus_only", "homekit", "homekit_matter")
OTA_SETTINGS = (
    "CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y",
    "CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT=y",
    "CONFIG_SECURE_SIGNED_APPS_RSA_SCHEME=y",
    "CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT=y",
    "CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH=y",
    "CONFIG_APP_RETRIEVE_LEN_ELF_SHA=64",
)
HYBRID_GENERIC = 'list(APPEND SDKCONFIG_DEFAULTS "profiles/${SUPRAMATIC_PROFILE}/sdkconfig.defaults")'


def expected_defaults(profile):
    files = ["sdkconfig.defaults"]
    if profile == "homekit_matter":
        files.append("profiles/homekit/sdkconfig.defaults")
    files.append(f"profiles/{profile}/sdkconfig.defaults")
    return files


def cmake_block():
    text = (ROOT / "CMakeLists.txt").read_text()
    start = text.index("if(NOT DEFINED SDKCONFIG_DEFAULTS)")
    end = text.index("\nendif()", start) + len("\nendif()")
    return text[start:end]


class ProfileDefaults(unittest.TestCase):
    def test_every_referenced_defaults_file_exists(self):
        for profile in PROFILES:
            for relative in expected_defaults(profile):
                self.assertTrue((ROOT / relative).is_file(), f"{profile}: {relative}")

    def test_cmake_encodes_the_inheritance_order(self):
        block = cmake_block()
        self.assertIn('set(SDKCONFIG_DEFAULTS "sdkconfig.defaults")', block)
        inherited = re.search(
            r'if\(SUPRAMATIC_PROFILE STREQUAL "homekit_matter"\)\s*'
            r'list\(APPEND SDKCONFIG_DEFAULTS "profiles/homekit/sdkconfig\.defaults"\)\s*'
            r"endif\(\)",
            block,
        )
        self.assertIsNotNone(inherited, "hybrid profile does not inherit the HomeKit defaults")
        # The profile-specific file is appended last, so it wins over inherited values.
        self.assertIn(HYBRID_GENERIC, block)
        self.assertGreater(block.index(HYBRID_GENERIC), block.index("endif()", inherited.start()))
        # A missing default file is a configuration error, not a silent fallback.
        self.assertIn("Missing SDKCONFIG_DEFAULTS entry", block)
        self.assertIn("FATAL_ERROR", block)

    def test_wrapper_passes_the_same_list(self):
        script = (ROOT / "scripts" / "ci-build-all.sh").read_text()
        generic = re.search(r'^\s*defaults="([^"]+)"\s*$', script, re.MULTILINE)
        self.assertIsNotNone(generic)
        self.assertEqual(
            generic.group(1).replace("$profile", "homekit").split(";"), expected_defaults("homekit")
        )
        self.assertEqual(
            generic.group(1).replace("$profile", "bus_only").split(";"),
            expected_defaults("bus_only"),
        )
        hybrid = re.search(
            r'if \[ "\$profile" = homekit_matter \]; then\s*defaults="([^"]+)"', script
        )
        self.assertIsNotNone(hybrid, "wrapper has no hybrid defaults branch")
        self.assertEqual(hybrid.group(1).split(";"), expected_defaults("homekit_matter"))

    def test_inherited_file_carries_the_signed_update_and_crash_contract(self):
        text = (ROOT / "profiles" / "homekit" / "sdkconfig.defaults").read_text()
        for setting in OTA_SETTINGS:
            self.assertIn(setting, text)
        # The root defaults disables rollback; only the inherited profile file enables it.
        self.assertIn(
            "# CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE is not set",
            (ROOT / "sdkconfig.defaults").read_text(),
        )

    def test_no_inheriting_profile_disables_the_contract(self):
        for profile in ("homekit", "homekit_matter"):
            text = (ROOT / "profiles" / profile / "sdkconfig.defaults").read_text()
            for setting in OTA_SETTINGS:
                symbol = setting.split("=")[0]
                self.assertNotIn(f"# {symbol} is not set", text, f"{profile} disables {symbol}")


if __name__ == "__main__":
    unittest.main()
