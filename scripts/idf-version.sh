#!/usr/bin/env bash
# Read the one immutable toolchain contract used by local builds and CI.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
pin="$(tr -d '\r\n' < "$root/esp-idf-toolchain.txt")"
if [[ ! "$pin" =~ ^v[0-9]+\.[0-9]+\.[0-9]+@sha256:[0-9a-f]{64}$ ]]; then
    echo 'idf-version: expected vX.Y.Z@sha256:<64 lowercase hex>' >&2
    exit 1
fi
case "${1:-}" in
    '') printf '%s\n' "${pin%@*}" ;;
    --image) printf 'ghcr.io/0bu/idf:%s\n' "$pin" ;;
    *) echo 'usage: idf-version.sh [--image]' >&2; exit 2 ;;
esac
