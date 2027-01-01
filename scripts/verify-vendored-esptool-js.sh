#!/usr/bin/env bash
# Verify the immutable npm source contract and the exact locally-served esptool-js bytes.
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
version=0.8.1
tarball_url="https://registry.npmjs.org/esptool-js/-/esptool-js-${version}.tgz"
expected_sri='sha512-pr+CruYIBWisdrM+BkmG7RY67Torfp3dXzjUvmFdbg1Wga5n8KkH062JoFf/YOO/Gx4MRPHYyG5uejMXwSunrQ=='
expected_bundle_sha256=a19b9baeb7a29aeb497f60aa547c207a975d60d0f6360a3f1d5644d9beec14df
expected_license_sha256=1c25f29242785d63e9adb0be7fdc137551dfbbc0756b622fcd26d9cd7de3a4f3
expected_notices_sha256=0e21099cc2b85cec7e6256fa8f1e0c5fd5291e961e7f56e45c6a035a369e8ce5
stub_version=1.5.0
stub_tarball_url="https://registry.npmjs.org/esp-flasher-stub/-/esp-flasher-stub-${stub_version}.tgz"
expected_stub_sri='sha512-EzT5sZXggqUB+yHeSPhKXKfmpzSaTtND7xbBEO19JTDnIfOhT6LA/yKYDmD12IDd6ZCGBpCb7pp15i3VXgqmNw=='
pako_version=2.1.0
pako_tarball_url="https://registry.npmjs.org/pako/-/pako-${pako_version}.tgz"
expected_pako_sri='sha512-w+eufiZ1WuJYgPXbV/PO3NCMEc3xqylkKHzp8bxp1uW4qaSNQUkwmLLEc3kKsfz8lpV1F8Ht3U1Cm+9Srog2ug=='
atob_version=2.0.0
atob_tarball_url="https://registry.npmjs.org/atob-lite/-/atob-lite-${atob_version}.tgz"
expected_atob_sri='sha512-LEeSAWeh2Gfa2FtlQE1shxQ8zi5F9GHarrGKz08TMdODD5T4eH6BMsvtnhbWZ+XQn+Gb6om/917ucvRu7l7ukw=='

vendor_dir="$repo_root/installer/vendor"
bundle="$vendor_dir/esptool-js-${version}.bundle.js"
license="$vendor_dir/esptool-js-${version}.LICENSE"
notices="$vendor_dir/esptool-js-${version}.THIRD-PARTY-NOTICES.txt"
index_html="$repo_root/installer/index.html"
serve_installer="$repo_root/scripts/serve-installer.py"
repo_license="$repo_root/LICENSES/esptool-js-Apache-2.0.txt"

sha256() {
  if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | awk '{print $1}'
  else shasum -a 256 "$1" | awk '{print $1}'; fi
}

for path in "$bundle" "$license" "$notices" "$index_html" "$serve_installer" "$repo_license"; do
  [[ -f "$path" && ! -L "$path" ]] || { echo "missing/unsafe vendored file: $path" >&2; exit 1; }
done

[[ "$(sha256 "$bundle")" == "$expected_bundle_sha256" ]] || {
  echo "vendored esptool-js bundle hash mismatch" >&2; exit 1;
}
[[ "$(sha256 "$license")" == "$expected_license_sha256" ]] || {
  echo "vendored esptool-js license hash mismatch" >&2; exit 1;
}
[[ "$(sha256 "$notices")" == "$expected_notices_sha256" ]] || {
  echo "vendored esptool-js third-party notices hash mismatch" >&2; exit 1;
}

# Reject stray esptool-js files left behind from other versions.
expected_vendor_files="$(printf '%s\n' \
  "esptool-js-${version}.LICENSE" \
  "esptool-js-${version}.THIRD-PARTY-NOTICES.txt" \
  "esptool-js-${version}.bundle.js" | LC_ALL=C sort)"
actual_vendor_files="$(find "$vendor_dir" -maxdepth 1 -name 'esptool-js-*' -exec basename {} \; | LC_ALL=C sort)"
[[ "$actual_vendor_files" == "$expected_vendor_files" ]] || {
  echo "unexpected esptool-js files in installer/vendor:" >&2
  printf '%s\n' "$actual_vendor_files" >&2
  exit 1
}

grep -Fq "from \"./vendor/esptool-js-${version}.bundle.js\"" "$index_html" || {
  echo "installer/index.html does not import esptool-js ${version}" >&2; exit 1;
}
grep -Fq "href=\"./vendor/esptool-js-${version}.LICENSE\"" "$index_html" || {
  echo "installer/index.html does not link esptool-js-${version}.LICENSE" >&2; exit 1;
}
grep -Fq "href=\"./vendor/esptool-js-${version}.THIRD-PARTY-NOTICES.txt\"" "$index_html" || {
  echo "installer/index.html does not link esptool-js-${version}.THIRD-PARTY-NOTICES.txt" >&2; exit 1;
}
grep -Fq "ESPTOOL_JS_VERSION = \"${version}\"" "$serve_installer" || {
  echo "scripts/serve-installer.py ESPTOOL_JS_VERSION differs from ${version}" >&2; exit 1;
}
grep -Fq "ESPTOOL_JS_BUNDLE_SHA256 = \"${expected_bundle_sha256}\"" "$serve_installer" || {
  echo "scripts/serve-installer.py ESPTOOL_JS_BUNDLE_SHA256 differs from pinned bundle hash" >&2; exit 1;
}
grep -Fq "esptool-js ${version} (npm), bundle.js, unmodified." "$repo_license" || {
  echo "LICENSES/esptool-js-Apache-2.0.txt version header differs from ${version}" >&2; exit 1;
}
grep -Fq "Tarball integrity: ${expected_sri}" "$repo_license" || {
  echo "LICENSES/esptool-js-Apache-2.0.txt SRI header differs from pinned SRI" >&2; exit 1;
}
grep -Fq "Bundle SHA-256: ${expected_bundle_sha256}" "$repo_license" || {
  echo "LICENSES/esptool-js-Apache-2.0.txt bundle hash header differs from pinned hash" >&2; exit 1;
}

case "${1:-}" in
  "") ;;
  --source)
    command -v curl >/dev/null 2>&1 || { echo "curl required for --source" >&2; exit 1; }
    command -v openssl >/dev/null 2>&1 || { echo "openssl required for --source" >&2; exit 1; }
    command -v python3 >/dev/null 2>&1 || { echo "python3 required for --source" >&2; exit 1; }
    temp="$(mktemp -d)"
    trap 'rm -rf "$temp"' EXIT
    fetch_sri() {
      local url="$1" out="$2" want_sri="$3" label="$4"
      curl -fsSL --retry 3 --retry-delay 2 --retry-all-errors --connect-timeout 10 --max-time 45 "$url" -o "$out"
      local got_sri
      got_sri="sha512-$(openssl dgst -sha512 -binary "$out" | openssl base64 -A)"
      [[ "$got_sri" == "$want_sri" ]] || {
        echo "${label} tarball SRI mismatch: expected $want_sri, got $got_sri" >&2; exit 1;
      }
    }
    fetch_sri "$tarball_url" "$temp/esptool.tgz" "$expected_sri" "esptool-js"
    tar -xOf "$temp/esptool.tgz" package/bundle.js > "$temp/bundle.js"
    tar -xOf "$temp/esptool.tgz" package/LICENSE > "$temp/LICENSE"
    cmp "$temp/bundle.js" "$bundle" || { echo "vendored bundle differs from npm tarball" >&2; exit 1; }
    cmp "$temp/LICENSE" "$license" || { echo "vendored license differs from npm tarball" >&2; exit 1; }

    fetch_sri "$stub_tarball_url" "$temp/stub.tgz" "$expected_stub_sri" "esp-flasher-stub"
    tar -xOf "$temp/stub.tgz" package/LICENSE-APACHE > "$temp/stub.LICENSE-APACHE"
    tar -xOf "$temp/stub.tgz" package/LICENSE-MIT > "$temp/stub.LICENSE-MIT"
    tar -xOf "$temp/stub.tgz" package/stubs/esp32s3.json > "$temp/esp32s3.json"

    fetch_sri "$pako_tarball_url" "$temp/pako.tgz" "$expected_pako_sri" "pako"
    tar -xOf "$temp/pako.tgz" package/LICENSE > "$temp/pako.LICENSE"
    tar -xOf "$temp/pako.tgz" package/dist/pako.esm.mjs > "$temp/pako.esm.mjs"

    fetch_sri "$atob_tarball_url" "$temp/atob.tgz" "$expected_atob_sri" "atob-lite"
    tar -xOf "$temp/atob.tgz" package/LICENSE.md > "$temp/atob.LICENSE.md"

    python3 - "$bundle" "$notices" "$temp" <<'PY'
import json, pathlib, re, sys

bundle = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8")
notices = pathlib.Path(sys.argv[2]).read_text(encoding="utf-8")
temp = pathlib.Path(sys.argv[3])

for name in ("stub.LICENSE-APACHE", "stub.LICENSE-MIT", "pako.LICENSE", "atob.LICENSE.md"):
    expected = (temp / name).read_text(encoding="utf-8").strip()
    if expected not in notices:
        raise SystemExit(f"vendored third-party notices missing verbatim {name}")

pako_esm = (temp / "pako.esm.mjs").read_text(encoding="utf-8")
zlib_match = re.search(
    r"// \(C\) 1995-2013 Jean-loup Gailly and Mark Adler[\s\S]*?// 3\. This notice may not be removed or altered from any source distribution\.",
    pako_esm,
)
if not zlib_match or zlib_match.group(0) not in notices:
    raise SystemExit("vendored third-party notices missing verbatim pako Zlib notice from package/dist/pako.esm.mjs")

stub = json.loads((temp / "esp32s3.json").read_text(encoding="utf-8"))
if stub["text"] not in bundle or stub["data"] not in bundle:
    raise SystemExit("vendored esptool-js bundle does not contain pinned esp-flasher-stub esp32s3 bytes")
PY
    ;;
  *) echo "usage: verify-vendored-esptool-js.sh [--source]" >&2; exit 2 ;;
esac

echo "vendored esptool-js $version: PASS (native ESM; ESPLoader/Transport named exports)"
