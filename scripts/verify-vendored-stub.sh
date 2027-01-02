#!/usr/bin/env bash
# Verify the immutable npm source contract and the exact locally-served esp-flasher-stub bytes.
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
version=2.2.0
tarball_url="https://registry.npmjs.org/esp-flasher-stub/-/esp-flasher-stub-${version}.tgz"
expected_sri='sha512-bkoFZf/BJV9cYqZdP4T+ktzGlMr6Y0OpMWEHkhL7BCLqrzjA7pve4PXASIRyYWQlMm7RHkKdrULyrEBJB+llaw=='
expected_stub_sha256=02363c2674ee9d8df3d2087ae3e68a3090b6cba14fa85c7c75c78c5d11e97ede
expected_apache_sha256=3caf7db4e38f3b3a5e6eb3d7004473188e03f2e18129a0da6289a02c012d7277
expected_mit_sha256=de9c9e7b2f939f909b27eea39630893885604c8cde7de4a822b53cb37d0036a0

vendor_dir="$repo_root/installer/vendor"
stub_json="$vendor_dir/esp-flasher-stub-${version}-esp32s3.json"
license_apache="$vendor_dir/esp-flasher-stub-${version}.LICENSE-APACHE"
license_mit="$vendor_dir/esp-flasher-stub-${version}.LICENSE-MIT"
flasher_mjs="$repo_root/installer/esp-serial-flasher.mjs"
web_installer_mjs="$repo_root/installer/web-installer.mjs"
serial_release_mjs="$repo_root/installer/serial-port-release.mjs"
index_html="$repo_root/installer/index.html"
serve_installer="$repo_root/scripts/serve-installer.py"
repo_license="$repo_root/LICENSES/esp-flasher-stub-Apache-2.0-OR-MIT.txt"

sha256() {
  if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | awk '{print $1}'
  else shasum -a 256 "$1" | awk '{print $1}'; fi
}

[[ -d "$vendor_dir" && ! -L "$vendor_dir" ]] || { echo "missing/unsafe vendor directory: $vendor_dir" >&2; exit 1; }

for path in "$stub_json" "$license_apache" "$license_mit" "$flasher_mjs" "$web_installer_mjs" "$serial_release_mjs" "$index_html" "$serve_installer" "$repo_license"; do
  [[ -f "$path" && ! -L "$path" ]] || { echo "missing/unsafe vendored file: $path" >&2; exit 1; }
done

[[ "$(sha256 "$stub_json")" == "$expected_stub_sha256" ]] || {
  echo "vendored esp-flasher-stub esp32s3.json hash mismatch" >&2; exit 1;
}
[[ "$(sha256 "$license_apache")" == "$expected_apache_sha256" ]] || {
  echo "vendored esp-flasher-stub LICENSE-APACHE hash mismatch" >&2; exit 1;
}
[[ "$(sha256 "$license_mit")" == "$expected_mit_sha256" ]] || {
  echo "vendored esp-flasher-stub LICENSE-MIT hash mismatch" >&2; exit 1;
}

# Reject stray esp-flasher-stub files from other versions and any leftover esptool-js artifacts.
expected_vendor_files="$(printf '%s\n' \
  "esp-flasher-stub-${version}-esp32s3.json" \
  "esp-flasher-stub-${version}.LICENSE-APACHE" \
  "esp-flasher-stub-${version}.LICENSE-MIT" | LC_ALL=C sort)"
actual_vendor_files="$(find "$vendor_dir" -maxdepth 1 \( -name 'esp-flasher-stub-*' -o -name 'esptool-js-*' \) -exec basename {} \; | LC_ALL=C sort)"
[[ "$actual_vendor_files" == "$expected_vendor_files" ]] || {
  echo "unexpected stub or esptool-js files in installer/vendor:" >&2
  printf '%s\n' "$actual_vendor_files" >&2
  exit 1;
}

awk -v path="stubPath: \"./vendor/esp-flasher-stub-${version}-esp32s3.json\"," \
    -v sha="stubSha256: \"${expected_stub_sha256}\"" '
  index($0, path) { expect_sha = 1; next }
  expect_sha {
    if (index($0, sha)) { found = 1; exit 0 }
    exit 1
  }
  END { exit(found ? 0 : 1) }
' "$flasher_mjs" || {
  echo "installer/esp-serial-flasher.mjs missing bound (stubPath, stubSha256) pair for esp32s3 ${version}" >&2; exit 1;
}
grep -Fq "href=\"./vendor/esp-flasher-stub-${version}.LICENSE-APACHE\"" "$index_html" || {
  echo "installer/index.html does not link esp-flasher-stub-${version}.LICENSE-APACHE" >&2; exit 1;
}
grep -Fq "href=\"./vendor/esp-flasher-stub-${version}.LICENSE-MIT\"" "$index_html" || {
  echo "installer/index.html does not link esp-flasher-stub-${version}.LICENSE-MIT" >&2; exit 1;
}
if grep -Fq "esptool-js" "$index_html"; then
  echo "installer/index.html must not reference esptool-js" >&2; exit 1;
fi
grep -Fq "ESP_FLASHER_STUB_VERSION = \"${version}\"" "$serve_installer" || {
  echo "scripts/serve-installer.py ESP_FLASHER_STUB_VERSION differs from ${version}" >&2; exit 1;
}
grep -Fq "ESP_FLASHER_STUB_ESP32S3_SHA256 = \"${expected_stub_sha256}\"" "$serve_installer" || {
  echo "scripts/serve-installer.py ESP_FLASHER_STUB_ESP32S3_SHA256 differs from pinned stub hash" >&2; exit 1;
}
grep -Fq "esp-flasher-stub ${version} (npm), stubs/esp32s3.json, unmodified." "$repo_license" || {
  echo "LICENSES/esp-flasher-stub-Apache-2.0-OR-MIT.txt version header differs from ${version}" >&2; exit 1;
}
grep -Fq "Tarball integrity: ${expected_sri}" "$repo_license" || {
  echo "LICENSES/esp-flasher-stub-Apache-2.0-OR-MIT.txt SRI header differs from pinned SRI" >&2; exit 1;
}
grep -Fq "Stub esp32s3.json SHA-256: ${expected_stub_sha256}" "$repo_license" || {
  echo "LICENSES/esp-flasher-stub-Apache-2.0-OR-MIT.txt stub hash header differs from pinned hash" >&2; exit 1;
}

if [[ "$#" -gt 1 ]] || { [[ "$#" -eq 1 ]] && [[ "$1" != "--source" ]]; }; then
  echo "usage: verify-vendored-stub.sh [--source]" >&2; exit 2
fi

if [[ "$#" -eq 1 ]]; then
  command -v curl >/dev/null 2>&1 || { echo "curl required for --source" >&2; exit 1; }
  command -v openssl >/dev/null 2>&1 || { echo "openssl required for --source" >&2; exit 1; }
  command -v python3 >/dev/null 2>&1 || { echo "python3 required for --source" >&2; exit 1; }
  temp="$(mktemp -d)"
  trap 'rm -rf "$temp"' EXIT
  curl -fsSL --proto =https --proto-redir =https --max-filesize 2097152 \
    --retry 3 --retry-delay 2 --retry-all-errors --connect-timeout 10 --max-time 45 \
    "$tarball_url" -o "$temp/stub.tgz"
  got_sri="sha512-$(openssl dgst -sha512 -binary "$temp/stub.tgz" | openssl base64 -A)"
  [[ "$got_sri" == "$expected_sri" ]] || {
    echo "esp-flasher-stub tarball SRI mismatch: expected $expected_sri, got $got_sri" >&2; exit 1;
  }
  tar -xOf "$temp/stub.tgz" package/stubs/esp32s3.json > "$temp/esp32s3.json"
  tar -xOf "$temp/stub.tgz" package/LICENSE-APACHE > "$temp/LICENSE-APACHE"
  tar -xOf "$temp/stub.tgz" package/LICENSE-MIT > "$temp/LICENSE-MIT"
  cmp "$temp/esp32s3.json" "$stub_json" || { echo "vendored esp32s3.json differs from npm tarball" >&2; exit 1; }
  cmp "$temp/LICENSE-APACHE" "$license_apache" || { echo "vendored LICENSE-APACHE differs from npm tarball" >&2; exit 1; }
  cmp "$temp/LICENSE-MIT" "$license_mit" || { echo "vendored LICENSE-MIT differs from npm tarball" >&2; exit 1; }

  python3 - "$repo_license" "$temp" <<'PY'
import pathlib, sys

repo_license = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8")
temp = pathlib.Path(sys.argv[2])
for name in ("LICENSE-MIT", "LICENSE-APACHE"):
    expected = (temp / name).read_text(encoding="utf-8").strip()
    if expected not in repo_license:
        raise SystemExit(f"LICENSES/esp-flasher-stub-Apache-2.0-OR-MIT.txt missing verbatim {name}")
PY
fi

echo "vendored esp-flasher-stub $version (esp32s3): PASS"
