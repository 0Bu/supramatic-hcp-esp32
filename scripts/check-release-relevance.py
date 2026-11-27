#!/usr/bin/env python3
"""Check whether exact main source qualifies for a new firmware package."""
import base64
import json
import os
import re
import subprocess
import sys


BOOTSTRAP_VERSION = "0.7.58-dev"
ARCHIVE_REF = "refs/heads/gh-pages"
COMMIT = re.compile(r"[0-9a-f]{40}")
DIGEST = re.compile(r"[0-9a-f]{64}")
VERSION = re.compile(r"(0|[1-9][0-9]{0,4})\.(0|[1-9][0-9]{0,4})\.(0|[1-9][0-9]{0,4})(?:-dev)?")
GIT = ["git", "--no-replace-objects"]

# Product sources and inputs to the released homekit_matter / ULP build.
# The external installer, signing/publishing tooling and version bump do not qualify.
FIRMWARE_PATHS = (
    "CMakeLists.txt",
    "sdkconfig.defaults",
    "partitions.csv",
    "profiles/homekit/sdkconfig.defaults",
    "profiles/homekit_matter/sdkconfig.defaults",
    "profiles/ulp/sdkconfig.defaults",
    "dependencies.lock.json",
    "dependencies.lock.homekit_matter",
    "esp-idf-toolchain.txt",
    "esp-matter-toolchain.txt",
    "security/ota-public-key.txt",
    "integrations/esp_hap/overlays.py",
    "scripts/check-ulp-poc.py",
    "scripts/product-ulp-contract.py",
    "main/www/ui.html",
    ":(glob)main/**/CMakeLists.txt",
    ":(glob)main/**/Kconfig*",
    ":(glob)main/**/idf_component.yml",
    ":(glob)main/**/*.c",
    ":(glob)main/**/*.cpp",
    ":(glob)main/**/*.h",
    ":(glob)main/**/*.hpp",
    ":(glob)main/**/*.S",
    ":(glob)main/**/*.ld",
    ":(glob)patches/esp-homekit-sdk/*.patch",
)


def version_key(version):
    match = VERSION.fullmatch(version) if isinstance(version, str) else None
    if not match:
        raise ValueError("Invalid firmware version")
    parts = tuple(map(int, match.groups()))
    if max(parts) > 65535:
        raise ValueError("Firmware version exceeds the OTA schema limits")
    return parts


def parse_json(raw):
    def unique_fields(pairs):
        result = dict(pairs)
        if len(result) != len(pairs):
            raise ValueError("Duplicate field in Pages archive metadata")
        return result

    data = json.loads(raw, object_pairs_hook=unique_fields)
    if not isinstance(data, dict):
        raise ValueError("Expected a Pages metadata object")
    return data


def github_json(repository, endpoint):
    raw = subprocess.check_output(
        ["gh", "api", "--hostname", "github.com", f"repos/{repository}/git/{endpoint}"],
        timeout=30,
    )
    return parse_json(raw)


def github_git(*args, timeout=30):
    return subprocess.run(
        [*GIT, "-c", "credential.helper=", "-c", "credential.helper=!gh auth git-credential",
         *args],
        env={**os.environ, "GIT_TERMINAL_PROMPT": "0"},
        capture_output=True, text=True, timeout=timeout,
    )


def fetch_main_history(repository):
    if git_output("rev-parse", "--is-shallow-repository") == "false":
        return
    # Fetch main and its blobs only. Archived release payloads are not source history.
    result = github_git(
        "fetch", "--quiet", "--unshallow", "--no-tags", "--no-recurse-submodules",
        f"https://github.com/{repository}.git", "refs/heads/main", timeout=90,
    )
    if result.returncode:
        raise ValueError("Could not read full current main history")


def archive_head(repository):
    result = github_git(
        "ls-remote", "--exit-code", "--refs", f"https://github.com/{repository}.git", ARCHIVE_REF,
    )
    if result.returncode == 2 and not result.stdout:
        return None
    match = re.fullmatch(rf"({COMMIT.pattern})\t{ARCHIVE_REF}\n", result.stdout)
    if result.returncode or not match:
        raise ValueError("Could not read the authenticated Pages archive ref")
    return match[1]


def archived_release(repository, head):
    commit = github_json(repository, f"commits/{head}")
    tree = commit["tree"]["sha"]
    if commit.get("sha") != head or not COMMIT.fullmatch(tree):
        raise ValueError("Pages archive commit did not resolve exactly")
    listing = github_json(repository, f"trees/{tree}?recursive=1")
    if listing.get("sha") != tree or listing.get("truncated") is not False:
        raise ValueError("Could not read the complete Pages archive tree")
    entries = {item["path"]: item for item in listing["tree"]}
    if len(entries) != len(listing["tree"]):
        raise ValueError("Duplicate path in the Pages archive tree")

    latest = entries["latest.json"]
    blob = latest["sha"]
    if (latest["mode"], latest["type"]) != ("100644", "blob") or not COMMIT.fullmatch(blob):
        raise ValueError("Pages latest.json is not a regular Git blob")
    stored = github_json(repository, f"blobs/{blob}")
    if (stored["sha"] != blob or stored["encoding"] != "base64"
            or type(stored["size"]) is not int or not 0 < stored["size"] <= 4096):
        raise ValueError("Invalid Pages latest.json blob")
    raw = base64.b64decode(stored["content"].replace("\n", ""), validate=True)
    if len(raw) != stored["size"]:
        raise ValueError("Incorrect Pages latest.json size")
    metadata = parse_json(raw)
    if (set(metadata) != {"version", "git_commit", "ota_zip_sha256", "source_tar_gz_sha256"}
            or not COMMIT.fullmatch(metadata["git_commit"])
            or not all(DIGEST.fullmatch(metadata[field])
                       for field in ("ota_zip_sha256", "source_tar_gz_sha256"))):
        raise ValueError("Invalid Pages latest.json release identity")
    version = metadata["version"]
    latest_version = version_key(version)
    retained = entries[f"versions/{version}/release.json"]
    if (retained["mode"], retained["type"], retained["sha"]) != ("100644", "blob", blob):
        raise ValueError("Pages latest.json differs from the retained release")
    versions = [path.split("/")[1] for path in entries
                if re.fullmatch(r"versions/[^/]+/release\.json", path)]
    if any(other != version and version_key(other) >= latest_version for other in versions):
        raise ValueError("Pages latest.json does not identify the latest retained version")
    return metadata


def git_output(*args):
    return subprocess.check_output([*GIT, *args], text=True, timeout=30).strip()


def source_version(commit):
    return git_output("show", f"{commit}:version.txt")


def release_needed(head, archive):
    if (git_output("rev-parse", "--is-shallow-repository") != "false"
            or not COMMIT.fullmatch(head) or git_output("rev-parse", "HEAD^{commit}") != head):
        raise ValueError("Expected exact main checkout with complete history")
    version = source_version(head)
    if archive is None:
        if version != BOOTSTRAP_VERSION:
            raise ValueError("The Pages archive is absent and this is not the bootstrap version")
        base = subprocess.check_output([*GIT, "hash-object", "-t", "tree", "--stdin"],
                                       input="", text=True, timeout=30).strip()
    else:
        base = archive["git_commit"]
        if (git_output("cat-file", "-t", base) != "commit"
                or subprocess.run([*GIT, "merge-base", "--is-ancestor", base, head],
                                  timeout=30).returncode
                or source_version(base) != archive["version"]):
            raise ValueError("Latest archived source is not an ancestor with the recorded version")

    diff = subprocess.run(
        [*GIT, "diff", "--quiet", "--no-ext-diff", "--no-textconv", "--no-renames",
         base, head, "--", *FIRMWARE_PATHS], timeout=30,
    ).returncode
    if diff == 0:
        return False
    if diff != 1:
        raise ValueError("Could not compare firmware inputs")
    if archive is not None:
        if version_key(version) <= version_key(archive["version"]):
            raise ValueError("Firmware inputs changed without advancing the archived version")
        if version.endswith("-dev"):
            raise ValueError("Only stable firmware may follow the bootstrap release")
    return True


def main():
    try:
        repository = os.environ["GITHUB_REPOSITORY"]
        if not re.fullmatch(r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+", repository):
            raise ValueError("Invalid GitHub repository")
        head = os.environ["GITHUB_SHA"]
        fetch_main_history(repository)
        pages_head = archive_head(repository)
        archive = archived_release(repository, pages_head) if pages_head else None
        eligible = release_needed(head, archive)
    except (KeyError, TypeError, AttributeError, OSError, subprocess.SubprocessError):
        sys.exit("Release relevance failed: could not read verified source and Pages archive")
    except ValueError as error:
        # Do not print raw metadata supplied by the archive.
        description = str(error) if type(error) is ValueError else "Invalid Pages archive metadata"
        sys.exit(f"Release relevance failed: {description}")
    if not eligible:
        print("No net firmware input changes since the latest archived release.", file=sys.stderr)
    print("true" if eligible else "false")


if __name__ == "__main__":
    main()
