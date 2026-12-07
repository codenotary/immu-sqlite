<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Changelog

All notable changes are listed here. Versions follow semantic versioning
from 1.0.0 on.

## Unreleased (0.1.0)

First public version, not yet released.

- SQLite extension that makes selected tables tamper-evident and immudb
  wire compatible: one committed SQLite transaction is one immudb
  transaction, byte-identical to immudb's format.
- Signed states, inclusion and consistency proofs for rows and
  transactions; verification in SQL or with the standalone C verifier.
- Optional current-value index: proofs that a row is the latest version, or
  that a key was never written.
- `immu_audit` and `immu_check` for tampering and readiness checks.
- `immu-ship`: Go sidecar that replicates the ledger to an immudb replica.
- npm package and Python wheels with prebuilt binaries for macOS on Apple
  silicon (11 or later) and Linux x86_64 and arm64 (glibc 2.28 or later),
  built and smoke-tested by `.github/workflows/release.yml`.
- `immu-monitor`: live flow map of a SQLite / immu-sqlite database, with an
  in-app probe and troubleshooting guidance.
- Operating notes for concurrent writers (`docs/operating-notes.md`).

Known gaps before 1.0 are tracked in `docs/phase6-release.md`: no Windows
or Intel macOS build yet, CI does not yet run the comparisons with immudb,
fuzzing and crash tests are not done, and the 24-hour soak has not run.
