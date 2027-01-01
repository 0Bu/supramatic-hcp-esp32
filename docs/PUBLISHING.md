# Public GitHub repository

Keep local bench captures, raw NVS dumps, credentials, and the private OTA
signing key out of the repository. Use a GitHub noreply commit email, include
the public trust anchor (`security/ota-public-key.txt`) and third-party notices,
and run the publication hygiene hooks before pushing:

```sh
git config core.hooksPath .githooks
python3 scripts/check-publication.py --index
python3 scripts/check-publication.py --history HEAD
```

Branch rules on `main` require pull requests, linear squash history, and both
`build` (`build.yml`) and `gates` (`pr-policy.yml`) checks with secret scanning
and push protection enabled.

On pull requests, `build.yml` runs `mechanical_gates` (publication privacy,
contract tests, hook selftests, formatting, host mocks, runtime integration
tests, and Linux sanitizers), while `pr-policy.yml` inspects inert PR metadata
and incoming Git objects without checking out untrusted PR code. Fork PRs are
exempt from maintainer same-repo Antigravity SHA stamps. Full 3-profile SDK
builds and the disposable-key ULP bridge check run locally via
`scripts/check-local.sh` and in CI on `push` to `main` and `workflow_dispatch`.
[Device acceptance](VALIDATION.md) is a separate check.

## License compatibility

First-party repository code is licensed under [MIT](../LICENSE).
`esp-homekit-sdk` and the adapter overlays under `integrations/esp_hap` are
governed by the [Espressif MIT License](../integrations/esp_hap/ESPRESSIF-LICENSE.txt)
for use on Espressif Systems products only. See [Attribution](REUSE.md) for all
third-party components and notices.

## Signed firmware

For a new release, run `ota-release` after the GitHub build for `main` passes.
The workflow skips packaging when firmware inputs match the last public release.
The default run verifies the key and bundle privately. Set `publish` to
publish the Web Installer and signed OTA ZIP, create the `v<version>` Git tag
on `main`, and publish a GitHub Release with the verified OTA assets (`ota.zip`,
signed `.bin`, `ota-artifact.json`, `ota-artifact.sig`, and `release.json`) once
the Pages deployment succeeds (`publish=false` and `redeploy_current=true` do
not create tags or GitHub Releases).
`OTA_SIGNING_KEY` must contain the RSA key matching the project trust anchor.
Only a newer stable version can be published. The device reads `stable.json`
and verifies the signed index and application under its version path.
Private signing verification is available with `publish` left off.

Pages serves only the current stable release under `versions/<version>/`.
Use `redeploy_current` by itself to prune older directories, refresh static Web
Installer assets from `main`, and redeploy the current signed firmware release
without building or signing. The installer requires Web Serial and an ESP32-S3
with at least 8 MiB. Confirm AtomS3 Lite and A131 physically before writing.

## Dependency updates

Renovate uses `RENOVATE_TOKEN`. The main ruleset requires the `build` and
`gates` checks and has no bypass actor. Non-firmware maintenance updates can
auto-merge (including major versions) once the scoped PR policy and required
checks pass: the Renovate action pin in `.github/workflows/renovate.yml`, the
host-test `actions/setup-node` action pin and Node runtime in
`.github/workflows/build.yml`, and aligned Playwright Docker/npm pins in
`scripts/test-home-browser.sh`. Firmware SDK, vendored or embedded runtime, and
publication workflow updates still require a manual merge. A Renovate merge runs
normal CI. Signed firmware packaging and publication are separate manual
actions.
