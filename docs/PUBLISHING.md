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
