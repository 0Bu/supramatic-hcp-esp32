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
resume=false
payload_export=""
if [[ "$1" == --redeploy-current ]]; then
    redeploy=true
elif [[ "$1" == --resume-current ]]; then
    resume=true
    payload_export="${3:-}"
    if [[ -z "$payload_export" || -e "$payload_export" || -L "$payload_export" ]]; then
        echo "archive-ota-site: --resume-current requires a fresh payload export path" >&2
        exit 1
    fi
else
    if [[ -L "$1" ]]; then
        echo "archive-ota-site: payload directory must not be a symlink" >&2
        exit 1
    fi
    payload=$(cd "$1" && pwd -P)
    python3 "$scripts/check-ota-site.py" "$payload"
    version=$(jq -er '.version' "$payload/release.json")
    if [[ "$(jq -er '.git_commit' "$payload/release.json")" != "$GITHUB_SHA" ]]; then
        echo "archive-ota-site: payload git_commit != $GITHUB_SHA" >&2
        exit 1
    fi
fi

work=$(mktemp -d "$RUNNER_TEMP/ota-site-source.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
remote="https://github.com/$GITHUB_REPOSITORY.git"
remote_git() {
    GIT_TERMINAL_PROMPT=0 git -c credential.helper= -c 'credential.helper=!gh auth git-credential' "$@"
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
elif [[ "$resume" == true ]]; then
    version=$current
    expected_version=$(tr -d '\r\n' < "$source/version.txt")
    if [[ "$version" != "$expected_version" ]]; then
        echo "archive-ota-site: archived version $version != source version $expected_version" >&2
        exit 1
    fi
else
    if [[ "$(printf '%s\n' "$current" "$version" | sort -V | tail -n1)" != "$version" ]]; then
        echo "archive-ota-site: version $version is older than archived version $current" >&2
        exit 1
    fi
fi
release="$work/versions/$version"

if [[ "$version" == "$current" ]]; then
    if [[ "$redeploy" == true ]]; then
        python3 "$scripts/serve-installer.py" --refresh-static-dir "$release/installer" --source-root "$source"
    else
        # A retry or resume keeps the original signed bytes for the exact same revision
        # (or a firmware-unchanged ancestor when resuming after a maintenance commit).
        archived_sha=$(jq -er '.git_commit' "$release/release.json")
        if [[ "$archived_sha" != "$GITHUB_SHA" ]]; then
            if [[ "$resume" == false ]] || ! (
                cd "$source" &&
                python3 "$scripts/check-release-relevance.py" --verify-resume-commit \
                    "$archived_sha" "$GITHUB_SHA" "$version"
            ); then
                echo "archive-ota-site: archived commit $archived_sha != $GITHUB_SHA" >&2
                exit 1
            fi
        fi
    fi
else
    mkdir "$release"
    cp -R -- "$payload/." "$release/"
    cp -- "$release/release.json" "$work/latest.json"
    printf '{"version":"%s"}\n' "$version" > "$work/stable.json"
fi
python3 "$scripts/check-ota-site.py" "$work" --write-installer-index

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
    commit_message="Publish current Stable OTA release $version"
    if [[ "$redeploy" == true ]]; then
        commit_message="Redeploy current Stable OTA site $version"
    fi
    git -C "$work" -c user.name=github-actions -c 'user.email=41898282+github-actions[bot]@users.noreply.github.com' \
        commit --quiet -m "$commit_message"
    remote_git -C "$work" push "$remote" HEAD:refs/heads/gh-pages
fi
mkdir "$site"
git -C "$work" archive --format=tar "$tree" | tar -xf - -C "$site"
if [[ -n "$payload_export" ]]; then
    mkdir "$payload_export"
    git -C "$work" archive --format=tar "$tree:versions/$version" | tar -xf - -C "$payload_export"
    python3 "$scripts/check-ota-site.py" "$payload_export"
fi
printf 'pages_commit=%s\n' "$(git -C "$work" rev-parse HEAD)" >> "$GITHUB_OUTPUT"
