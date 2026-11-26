#!/usr/bin/env bash
# Store immutable releases on gh-pages and export only the tracked Pages files.
set -euo pipefail
scripts=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
[[ ! -L "$1" ]]
payload=$(cd "$1" && pwd -P)
site=$2
[[ "$GITHUB_REF" == refs/heads/main ]]
[[ "$(gh api "repos/$GITHUB_REPOSITORY/git/ref/heads/main" --jq '.object.sha')" == "$GITHUB_SHA" ]]
[[ ! -e "$site" && ! -L "$site" ]]
python3 "$scripts/check-ota-site.py" "$payload"
version=$(jq -er '.version' "$payload/release.json")
[[ "$version" =~ ^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)-dev$ ]]
[[ "$(jq -er '.git_commit' "$payload/release.json")" == "$GITHUB_SHA" ]]

work=$(mktemp -d "$RUNNER_TEMP/ota-site-source.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
git -C "$work" init --quiet --initial-branch=gh-pages
remote="https://github.com/$GITHUB_REPOSITORY.git"
remote_git() {
    git -C "$work" -c credential.helper= -c 'credential.helper=!gh auth git-credential' "$@"
}
if remote_git ls-remote --exit-code "$remote" refs/heads/gh-pages >/dev/null; then
    remote_git fetch --quiet --depth=1 --no-tags "$remote" refs/heads/gh-pages
    python3 "$scripts/check-ota-site.py" "$work" FETCH_HEAD
    git -C "$work" switch --quiet -C gh-pages FETCH_HEAD
else
    [[ "$?" == 2 ]]
fi

release="$work/versions/$version"
if [[ -e "$release" ]]; then
    # A retry keeps the original signed bytes, including their randomized RSA-PSS signatures.
    [[ "$(jq -er '.git_commit' "$release/release.json")" == "$GITHUB_SHA" ]]
else
    mkdir -p "$release"
    cp -- "$payload/ota.zip" "$payload/source.tar.gz" "$payload/release.json" "$release/"
    cp -R -- "$payload/installer" "$release/installer"
fi
for spec in 'ota.zip ota_zip_sha256' 'source.tar.gz source_tar_gz_sha256'; do
    read -r filename field <<< "$spec"
    expected=$(jq -er --arg field "$field" '.[$field]' "$release/release.json")
    [[ "$expected" =~ ^[0-9a-f]{64}$ ]]
    actual=$(sha256sum "$release/$filename")
    [[ "${actual%% *}" == "$expected" ]]
done

if [[ -f "$work/latest.json" ]]; then
    current=$(jq -er '.version' "$work/latest.json")
    [[ "$current" =~ ^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)-dev$ ]]
    [[ "$(printf '%s\n' "$current" "$version" | sort -V | tail -1)" == "$version" ]]
fi
cp -- "$release/release.json" "$work/latest.json"
touch "$work/.nojekyll"
cat > "$work/index.html" <<PAGE
<!doctype html>
<html lang="en">
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta http-equiv="refresh" content="0; url=versions/$version/installer/">
<title>supramatic-hcp-esp32</title>
<a href="versions/$version/installer/">Web Installer</a>
<a href="versions/$version/ota.zip">Signed OTA</a>
<a href="versions/$version/source.tar.gz">Source</a>
</html>
PAGE
git -C "$work" add --all
tree=$(git -C "$work" write-tree)
python3 "$scripts/check-ota-site.py" "$work" "$tree"
if ! git -C "$work" diff --cached --quiet; then
    git -C "$work" -c user.name=github-actions -c 'user.email=41898282+github-actions[bot]@users.noreply.github.com' \
        commit --quiet -m "Archive OTA release $version"
    remote_git push "$remote" HEAD:refs/heads/gh-pages
fi
mkdir "$site"
git -C "$work" archive --format=tar "$tree" | tar -xf - -C "$site"
