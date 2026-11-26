#!/usr/bin/env bash
# Bound the SDK's nested GN/Ninja build as well as CMake's outer build.
set -euo pipefail
jobs=1
if [[ ${SUPRAMATIC_CI_BUILD:-0} == 1 ]]; then
    jobs=2
fi
exec "${SUPRAMATIC_REAL_NINJA:?missing original Ninja}" "-j$jobs" "$@"
