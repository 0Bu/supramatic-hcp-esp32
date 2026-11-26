#!/usr/bin/env bash
# Bound the SDK's nested GN/Ninja build as well as CMake's outer build.
set -euo pipefail
exec "${SUPRAMATIC_REAL_NINJA:?missing original Ninja}" -j1 "$@"
