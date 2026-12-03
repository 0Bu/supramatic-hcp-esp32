#!/usr/bin/env bash
# Production MCP HTTP server handler tests against bounded fakes.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
build_dir="$(mktemp -d "${TMPDIR:-/tmp}/supramatic-mcp.XXXXXX")"
trap 'rm -rf "$build_dir"' EXIT
flags=(-std=c++17 -Wall -Wextra -Werror)
if [ "${SUPRAMATIC_SANITIZERS:-0}" = 1 ]; then
    flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer)
fi
"${CXX:-c++}" "${flags[@]}" -I"$root/main" -I"$root/test/fakes" \
    "$root/main/mcp_server.cpp" "$root/test/test_mcp_runtime.cpp" -o "$build_dir/mcp_runtime"
"$build_dir/mcp_runtime"
