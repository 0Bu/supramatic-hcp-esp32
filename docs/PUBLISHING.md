# Private GitHub repository

Start from a reviewed root commit with an approved alias and noreply email.
Keep earlier local history, bench captures, credentials and the private OTA
key out of the repository. Include the public trust anchor and license notices.

```sh
git config core.hooksPath .githooks
python3 scripts/check-publication.py --index
python3 scripts/check-publication.py --history HEAD
```

Create the repository with **Private** visibility and verify it before
pushing the audited `main` branch. On the first PR, verify the check contexts
from the `build` and `pr-policy` workflows (jobs `build` and `gates`).
Require both checks and PRs on `main` if the plan supports branch protection.
Enable secret scanning and push protection where available.

CI runs host tests and firmware builds. Its bridge check uses a disposable
signing key. [Device acceptance](VALIDATION.md) is a separate check.

## Signed firmware

Run `ota-release` from a `main` revision whose GitHub build passed.
The workflow skips packaging when firmware inputs match the last public release.
The default run verifies the key and bundle privately. Set `publish` to
publish the Web Installer, signed OTA ZIP and matching source archive.
`OTA_SIGNING_KEY` must contain the RSA key matching the project trust anchor.
The public development build is limited to the `0.7.58-dev` bootstrap.
The device checks `stable.json` for newer stable versions and verifies the
signed index and application under the immutable version path.

Before public distribution, resolve the linked
[Espressif HAP license](../integrations/esp_hap/ESPRESSIF-LICENSE.txt) in the
AGPL combination and confirm the source offer for the device Web UI.
Private signing verification is available with `publish` left off.

Pages retains immutable downloads under `versions/<version>/`. The installer
requires Web Serial and an ESP32-S3 with at least 8 MiB. Confirm AtomS3 Lite
and A131 physically before writing. The [OTA client](OTA.md) installs a
compatible signed bundle over the authenticated LAN interface.

## Dependency updates

Renovate uses `RENOVATE_TOKEN`. The main ruleset requires the `build` and
`gates` checks and has no bypass actor. Only same-major updates to the Renovate and
host-test Node setup action pins can auto-merge. SDK, vendored runtime and
other dependency updates need a manual merge. A Renovate merge runs normal
CI. Signed firmware packaging and publication are separate manual actions.
