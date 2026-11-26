#!/usr/bin/env bash
set -euo pipefail
[[ ${RUNNER_ENVIRONMENT:-} == github-hosted ]]
docker_root="$(docker info --format '{{.DockerRootDir}}')"
df -h -- "$GITHUB_WORKSPACE" "$docker_root"
# Remove only unused software preinstalled by the Ubuntu runner image.
for sdk in /usr/local/lib/android/sdk /usr/share/dotnet /usr/local/.ghcup /opt/hostedtoolcache/CodeQL; do
  if [ -d "$sdk" ] && [ ! -L "$sdk" ]; then
    sudo -n du -sh -- "$sdk"
    sudo -n rm -rf --one-file-system -- "$sdk"
  fi
done
df -h -- "$GITHUB_WORKSPACE" "$docker_root"
