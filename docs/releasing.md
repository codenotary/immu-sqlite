<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Releasing

A release publishes, from one tag:

| What | Where | Built by |
| --- | --- | --- |
| npm package `immu-sqlite` (prebuilt binaries, loader, monitor probe, `immu-monitor`) | npmjs.com | `tools/package.py npm` |
| Python wheels `immu-sqlite`, one per platform | pypi.org | `tools/package.py wheel` |
| Source and binary tarballs, the package files | GitHub Releases | `make dist` |

Platforms with prebuilt binaries: macOS on Apple silicon (11 or later),
Linux x86_64 and arm64 (glibc 2.28 or later, built in the `manylinux_2_28`
images). Intel macOS and Windows are not built yet; users build from source.

The workflow is `.github/workflows/release.yml`:

1. **build:** `make sqlite` and `make IMMUDB=0 dist` on each platform (the
   release tests run first), and a check of the binary's minimum macOS or
   highest glibc symbol.
2. **package:** the npm package and the wheels, from those exact tarballs;
   `twine check`, `auditwheel show`, `npm pack`.
3. **smoke:** install both packages on Ubuntu 22.04 (x86_64), Ubuntu 24.04
   (arm64) and macOS 14, and run the README quick starts exactly as written.
4. **publish-npm**, **publish-pypi**, **github-release:** only for a `v*` tag.

A manual run (Actions, Release, Run workflow) does steps 1 to 3 and
publishes nothing: use it to check a release before tagging.

## One-time setup

- **npm:** create an automation access token for the account or
  organisation that will own `immu-sqlite`, and store it as the repository
  secret `NPM_TOKEN`. Create a GitHub environment `npm` (Settings,
  Environments); add required reviewers if a person should approve each
  publish.
- **PyPI:** on pypi.org, add a pending trusted publisher for project
  `immu-sqlite`: owner `codenotary`, repository `immu-sqlite`, workflow
  `release.yml`, environment `pypi`. Create the GitHub environment `pypi`.
  No token is stored.

## Each release

1. Set the version in all four places (the workflow and `tools/package.py`
   refuse a mismatch):
   - `src/immu.h` (`IMMU_VERSION`)
   - `bindings/node/package.json`
   - `bindings/python/pyproject.toml`
   - `bindings/python/immu_sqlite/__init__.py` (`__version__`)
2. Move the `CHANGELOG.md` entry from "Unreleased" to the version.
3. Optional: run the Release workflow by hand and check the artifacts.
4. Tag and push:

   ```sh
   git tag v0.1.0
   git push origin v0.1.0
   ```

## Building the packages locally

```sh
make sqlite && make IMMUDB=0 dist     # build/dist/immu-sqlite-<v>-<os>-<arch>.tar.gz
python3 tools/package.py npm   --out build/pkg/npm   build/dist/*.tar.gz
python3 tools/package.py wheel --out build/pkg/wheel build/dist/*.tar.gz
```

`tools/package.py` needs Python 3.11 or later. A local build carries only
this machine's platform.
