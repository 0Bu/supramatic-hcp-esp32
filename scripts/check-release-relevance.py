#!/usr/bin/env python3
"""Check whether exact main source qualifies for a new firmware package."""
import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import subprocess
import sys


ARCHIVE_REF = "refs/heads/gh-pages"
COMMIT = re.compile(r"[0-9a-f]{40}")
DIGEST = re.compile(r"[0-9a-f]{64}")
GIT = ["git", "--no-replace-objects"]
VERSIONS = runpy.run_path(str(Path(__file__).with_name("ota_version.py")))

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
    return VERSIONS["public_version"](version)[0]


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


def github_api_json(repository, endpoint):
    raw = subprocess.check_output(
        ["gh", "api", "--hostname", "github.com", f"repos/{repository}/{endpoint}"],
        timeout=30,
    )
    return json.loads(raw)


def _read_archive_entries(repository, head):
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
    return entries


def _read_small_blob(repository, entry, label, *, max_size=4096):
    blob = entry["sha"]
    if (entry["mode"], entry["type"]) != ("100644", "blob") or not COMMIT.fullmatch(blob):
        raise ValueError(f"Pages {label} is not a regular Git blob")
    stored = github_json(repository, f"blobs/{blob}")
    if (stored["sha"] != blob or stored["encoding"] != "base64"
            or type(stored["size"]) is not int or not 0 < stored["size"] <= max_size):
        raise ValueError(f"Invalid Pages {label} blob")
    raw = base64.b64decode(stored["content"].replace("\n", ""), validate=True)
    if len(raw) != stored["size"]:
        raise ValueError(f"Incorrect Pages {label} size")
    return raw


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
    entries = _read_archive_entries(repository, head)
    latest = entries["latest.json"]
    blob = latest["sha"]
    raw = _read_small_blob(repository, latest, "latest.json")
    metadata = parse_json(raw)
    required = {"version", "git_commit", "ota_zip_sha256"}
    allowed = required | {"source_tar_gz_sha256"}
    digest_fields = [field for field in ("ota_zip_sha256", "source_tar_gz_sha256") if field in metadata]
    if (not required.issubset(metadata) or not set(metadata).issubset(allowed)
            or not COMMIT.fullmatch(metadata["git_commit"])
            or not all(DIGEST.fullmatch(metadata[field]) for field in digest_fields)):
        raise ValueError("Invalid Pages latest.json release identity")
    version = metadata["version"]
    latest_version = version_key(version)
    retained = entries[f"versions/{version}/release.json"]
    if (retained["mode"], retained["type"], retained["sha"]) != ("100644", "blob", blob):
        raise ValueError("Pages latest.json differs from the retained release")
    versions = [path.split("/")[1] for path in entries
                if re.fullmatch(r"versions/[^/]+/release\.json", path)]
    if any(other != version and VERSIONS["parse_version"](other)[0] >= latest_version for other in versions):
        raise ValueError("Pages latest.json does not identify the latest retained version")
    return metadata


def archived_release_asset_identities(repository, pages_head, metadata):
    entries = _read_archive_entries(repository, pages_head)
    version = metadata["version"]
    app_name = VERSIONS["app_filename"](version)
    prefix = f"versions/{version}"
    release_raw = _read_small_blob(repository, entries[f"{prefix}/release.json"], "release.json")
    artifact_raw = _read_small_blob(repository, entries[f"{prefix}/ota-artifact.json"], "ota-artifact.json")
    sig_raw = _read_small_blob(repository, entries[f"{prefix}/ota-artifact.sig"], "ota-artifact.sig")
    artifact = parse_json(artifact_raw)
    if (artifact.get("version") != version or artifact.get("file") != app_name
            or not isinstance(artifact.get("sha256"), str)
            or not DIGEST.fullmatch(artifact["sha256"])):
        raise ValueError("Invalid Pages ota-artifact.json metadata")
    ota_zip = entries[f"{prefix}/ota.zip"]
    app_entry = entries[f"{prefix}/{app_name}"]
    for label, entry in (("ota.zip", ota_zip), (app_name, app_entry)):
        if ((entry["mode"], entry["type"]) != ("100644", "blob")
                or type(entry.get("size")) is not int or entry["size"] <= 0):
            raise ValueError(f"Invalid Pages {label} entry")
    return {
        "ota.zip": (ota_zip["size"], metadata["ota_zip_sha256"]),
        app_name: (app_entry["size"], artifact["sha256"]),
        "ota-artifact.json": (len(artifact_raw), hashlib.sha256(artifact_raw).hexdigest()),
        "ota-artifact.sig": (len(sig_raw), hashlib.sha256(sig_raw).hexdigest()),
        "release.json": (len(release_raw), hashlib.sha256(release_raw).hexdigest()),
    }


def is_commit_between(base, mid, head):
    if not (COMMIT.fullmatch(base) and COMMIT.fullmatch(mid) and COMMIT.fullmatch(head)):
        return False
    return (
        subprocess.run([*GIT, "cat-file", "-e", f"{mid}^{{commit}}"], timeout=30).returncode == 0
        and subprocess.run([*GIT, "merge-base", "--is-ancestor", base, mid], timeout=30).returncode == 0
        and subprocess.run([*GIT, "merge-base", "--is-ancestor", mid, head], timeout=30).returncode == 0
    )


def pages_deployment_complete(repository, head, archived_sha=None):
    deployments = github_api_json(repository, "deployments?environment=github-pages&per_page=10")
    if not isinstance(deployments, list) or not deployments:
        return False
    latest = deployments[0]
    if not isinstance(latest, dict) or type(latest.get("id")) is not int:
        return False
    sha = latest.get("sha")
    accepted = {head} if not archived_sha else {head, archived_sha}
    if sha not in accepted:
        if not (archived_sha and isinstance(sha, str) and is_commit_between(archived_sha, sha, head)):
            return False
    statuses = github_api_json(repository, f"deployments/{latest['id']}/statuses?per_page=10")
    if not isinstance(statuses, list) or not statuses:
        return False
    return isinstance(statuses[0], dict) and statuses[0].get("state") == "success"


def release_complete(repository, tag, head, expected_assets):
    publisher = runpy.run_path(str(Path(__file__).with_name("publish-github-release.py")))
    return bool(publisher["release_is_complete"](repository, tag, head, expected_assets))


def firmware_unchanged_ancestor(base, head, expected_version):
    if not COMMIT.fullmatch(base) or not COMMIT.fullmatch(head):
        return False
    if (git_output("rev-parse", "--is-shallow-repository") != "false"
            or git_output("rev-parse", "HEAD^{commit}") != head):
        return False
    if (subprocess.run([*GIT, "cat-file", "-e", f"{base}^{{commit}}"], timeout=30).returncode
            or subprocess.run([*GIT, "merge-base", "--is-ancestor", base, head], timeout=30).returncode):
        return False
    if source_version(base) != expected_version or source_version(head) != expected_version:
        return False
    diff = subprocess.run(
        [*GIT, "diff", "--quiet", "--no-ext-diff", "--no-textconv", "--no-renames",
         base, head, "--", *FIRMWARE_PATHS], timeout=30,
    ).returncode
    return diff == 0


def resume_needed(repository, head, pages_head, archive):
    if archive is None or not pages_head:
        return False
    archived_sha = archive.get("git_commit")
    version = archive.get("version")
    if not isinstance(archived_sha, str) or not isinstance(version, str):
        return False
    if source_version(head) != version:
        return False
    if archived_sha != head and not firmware_unchanged_ancestor(archived_sha, head, version):
        return False
    version_key(version)
    if not pages_deployment_complete(repository, head, archived_sha):
        return True
    expected = archived_release_asset_identities(repository, pages_head, archive)
    return not release_complete(repository, f"v{version}", archived_sha, expected)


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
        raise ValueError("The public Stable archive is missing")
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
    if version_key(version) <= version_key(archive["version"]):
        raise ValueError("Firmware inputs changed without advancing the archived version")
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--github-output",
        type=Path,
        default=None,
        help="Optional GITHUB_OUTPUT file to write eligible and resume flags",
    )
    parser.add_argument(
        "--verify-resume-commit",
        nargs=3,
        metavar=("ARCHIVED_SHA", "HEAD_SHA", "VERSION"),
        default=None,
        help="Verify that ARCHIVED_SHA is a firmware-unchanged ancestor of HEAD_SHA with VERSION",
    )
    args = parser.parse_args()
    if args.verify_resume_commit is not None:
        archived_sha, head_sha, version = args.verify_resume_commit
        try:
            version_key(version)
            if not firmware_unchanged_ancestor(archived_sha, head_sha, version):
                sys.exit(
                    f"Release relevance failed: archived commit {archived_sha} is not a "
                    f"firmware-unchanged ancestor of {head_sha} for version {version}"
                )
        except (ValueError, subprocess.SubprocessError):
            sys.exit("Release relevance failed: invalid resume commit verification inputs")
        return
    try:
        repository = os.environ["GITHUB_REPOSITORY"]
        if not re.fullmatch(r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+", repository):
            raise ValueError("Invalid GitHub repository")
        head = os.environ["GITHUB_SHA"]
        publish_mode = os.environ.get("PUBLISH") == "true"
        fetch_main_history(repository)
        pages_head = archive_head(repository)
        archive = archived_release(repository, pages_head) if pages_head else None
        eligible = release_needed(head, archive)
        resume = (
            not eligible
            and publish_mode
            and resume_needed(repository, head, pages_head, archive)
        )
    except (KeyError, TypeError, AttributeError, OSError, RuntimeError, subprocess.SubprocessError):
        sys.exit("Release relevance failed: could not read verified source and Pages archive")
    except ValueError as error:
        # Do not print raw metadata supplied by the archive.
        description = str(error) if type(error) is ValueError else "Invalid Pages archive metadata"
        sys.exit(f"Release relevance failed: {description}")
    if resume:
        print(
            "Verified archive matches current commit/version with incomplete publication; resuming.",
            file=sys.stderr,
        )
    elif not eligible:
        print("No net firmware input changes since the latest archived release.", file=sys.stderr)
    if args.github_output is not None:
        with args.github_output.open("a", encoding="utf-8") as stream:
            stream.write(f"eligible={'true' if eligible else 'false'}\n")
            stream.write(f"resume={'true' if resume else 'false'}\n")
    print("true" if eligible else "false")


if __name__ == "__main__":
    main()
