#!/usr/bin/env bash
# Exercise authenticated resident import with a disposable trust anchor.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$root"
python3 scripts/fetch-components.py --check
work="$(mktemp -d "$root/.cache/supramatic-bridge-ci.XXXXXX")"
trap 'rm -rf "$work"' EXIT
mkdir "$work/source"
for path in CMakeLists.txt version.txt sdkconfig.defaults partitions.csv esp-idf-toolchain.txt \
    esp-matter-toolchain.txt dependencies.lock.json dependencies.lock.homekit \
    dependencies.lock.homekit_matter main profiles scripts integrations security; do
    cp -R "$path" "$work/source/"
done
# A fresh Git checkout has a patches directory only when patches are tracked.
if [ -d patches ]; then
    cp -R patches "$work/source/"
fi
mkdir "$work/source/.cache"
cp -R .cache/vendor "$work/source/.cache/"
umask 077
openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:3072 -out "$work/key.pem"
openssl pkey -in "$work/key.pem" -pubout -out "$work/source/security/ota-public-key.txt"
cd "$work/source"
scripts/matter-docker.sh scripts/ci-build-all.sh --transport ulp homekit_matter
scripts/sign-ota.sh "$work/key.pem" dist/resident --build-dir build/homekit_matter_ulp
scripts/matter-docker.sh python3 scripts/verify-ota-artifact.py dist/resident
scripts/matter-docker.sh scripts/ci-build-all.sh --transport ulp \
    --resident-bundle dist/resident homekit_matter
