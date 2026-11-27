"""Version contract shared by signed OTA artifacts and public releases."""
import re

BOOTSTRAP_VERSION = "0.7.58-dev"
VERSION = re.compile(r"(0|[1-9][0-9]{0,4})\.(0|[1-9][0-9]{0,4})\.(0|[1-9][0-9]{0,4})(-dev)?\Z")


def parse_version(text):
    match = VERSION.fullmatch(text) if isinstance(text, str) else None
    if match is None:
        raise ValueError("Invalid firmware version")
    parts = tuple(map(int, match.groups()[:3]))
    if any(part > 65535 for part in parts):
        raise ValueError("Firmware version exceeds the OTA schema limits")
    return parts, "dev" if match[4] else "stable"


def public_version(text):
    parts, channel = parse_version(text)
    if text != BOOTSTRAP_VERSION and (channel != "stable" or parts <= parse_version(BOOTSTRAP_VERSION)[0]):
        raise ValueError("Publication requires the bootstrap or a numerically newer stable version")
    return parts, channel


def app_filename(version):
    parse_version(version)
    return f"supramatic-hcp-esp32-{version}.bin"
