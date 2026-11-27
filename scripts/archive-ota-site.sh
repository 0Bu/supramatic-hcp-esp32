#!/usr/bin/env bash
# Keep only the current stable release and export the verified Git tree to Pages.
set -euo pipefail
scripts=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
source=$(pwd -P)
site=$2
[[ ! -e "$site" && ! -L "$site" ]]

require_current_main() {
    [[ "$GITHUB_REF" == refs/heads/main ]]
    [[ "$(git rev-parse HEAD)" == "$GITHUB_SHA" ]]
    [[ "$(gh api "repos/$GITHUB_REPOSITORY/git/ref/heads/main" --jq '.object.sha')" == "$GITHUB_SHA" ]]
}
require_current_main

redeploy=false
if [[ "$1" == --redeploy-current ]]; then
    redeploy=true
else
    [[ ! -L "$1" ]]
    payload=$(cd "$1" && pwd -P)
    python3 "$scripts/check-ota-site.py" "$payload"
    version=$(jq -er '.version' "$payload/release.json")
    [[ "$(jq -er '.git_commit' "$payload/release.json")" == "$GITHUB_SHA" ]]
fi

work=$(mktemp -d "$RUNNER_TEMP/ota-site-source.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
remote="https://github.com/$GITHUB_REPOSITORY.git"
remote_git() {
    git -c credential.helper= -c 'credential.helper=!gh auth git-credential' "$@"
}
if [[ "$(git rev-parse --is-shallow-repository)" == true ]]; then
    remote_git fetch --quiet --unshallow --no-tags --no-recurse-submodules "$remote" refs/heads/main
fi
git -C "$work" init --quiet --initial-branch=gh-pages
remote_git -C "$work" fetch --quiet --depth=1 --no-tags "$remote" refs/heads/gh-pages
python3 "$scripts/check-ota-site.py" "$work" FETCH_HEAD --before-prune --source-checkout "$source"
git -C "$work" switch --quiet -C gh-pages FETCH_HEAD

current=$(jq -er '.version' "$work/latest.json")
if [[ "$redeploy" == true ]]; then
    version=$current
else
    [[ "$(printf '%s\n' "$current" "$version" | sort -V | tail -n1)" == "$version" ]]
fi
release="$work/versions/$version"

render_index() {
    cat <<PAGE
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
}

if [[ "$version" == "$current" ]]; then
    cmp -s "$work/index.html" <(render_index)
    if [[ "$redeploy" == false ]]; then
        # A retry keeps the original signed bytes and source for the same revision.
        [[ "$(jq -er '.git_commit' "$release/release.json")" == "$GITHUB_SHA" ]]
    fi
else
    mkdir "$release"
    cp -R -- "$payload/." "$release/"
    cp -- "$release/release.json" "$work/latest.json"
    printf '{"version":"%s"}\n' "$version" > "$work/stable.json"
    render_index > "$work/index.html"
fi

for obsolete in "$work"/versions/*; do
    if [[ "$obsolete" != "$release" ]]; then
        git -C "$work" rm -r -q -- "${obsolete#"$work/"}"
    fi
done

git -C "$work" add --all
tree=$(git -C "$work" write-tree)
python3 "$scripts/check-ota-site.py" "$work" "$tree" --source-checkout "$source"
require_current_main
if ! git -C "$work" diff --cached --quiet; then
    git -C "$work" -c user.name=github-actions -c 'user.email=41898282+github-actions[bot]@users.noreply.github.com' \
        commit --quiet -m "Publish current Stable OTA release $version"
    remote_git -C "$work" push "$remote" HEAD:refs/heads/gh-pages
fi
mkdir "$site"
git -C "$work" archive --format=tar "$tree" | tar -xf - -C "$site"
printf 'pages_commit=%s\n' "$(git -C "$work" rev-parse HEAD)" >> "$GITHUB_OUTPUT"
