<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# immu-sqlite

A single-file C extension that makes selected SQLite tables tamper-evident and
immudb wire compatible. The design is in `docs/plan.md`. Read it fully before
doing anything; it is the source of truth.

## Current status

Phases 0 to 5 are done (2026-11-15). Each has its exit test passing, its
results in `docs/phaseN-results.md` and a benchmark against SQLite and
immudb in `docs/bench-results.md`. Phase 6 (release readiness,
`docs/phase6-release.md`) is in progress: only R1.1 and R7.5 have a verdict
in `docs/phase6-results.md`. A WebAssembly build exists under `wasm/`
(plan-change 57). The status of each plan-change is in
`docs/plan-changes.md`; items not marked applied await the owner.

The public repository `codenotary/immu-sqlite` is prepared as a 0.1.0
preview and holds one commit; the development history is kept in a
private repository. Nothing is published to npm or PyPI and no
version is tagged.

If a gate fails, stop and report. Do not work around it and do not weaken the
gate. A failed gate means `docs/plan.md` changes, and that is the owner's call.

## Ground rules

- **Language:** C99. The development form is `src/immu.c`, `src/immu.h`,
  `src/immu_verify.c`, `src/immu_verify.h` (plus `immu_inspect.c` and
  `immu_index.c`, included by `immu.c`). The release form is generated from
  it by `tools/amalgamate.py` (`make amalgamation`): one `immu.c`/`immu.h`
  and a standalone `immu_verify.c`/`.h` in `build/dist/`. The generated files
  are the release deliverables (plan-change 31); never edit them by hand. No external libraries at
  build or run time. Spike code may use Go or Python and lives under
  `spike/`; the replication sidecar `immu-ship` is Go under `ship/`.
- **Licence:** AGPL-3.0-only plus a commercial licence (owner, 2026-12-03). Every source file starts with
  `SPDX-License-Identifier: AGPL-3.0-only`.
  Exception: vendored third-party code under `src/vendor/` keeps its own
  licence and notice (micro-ecc v1.2: BSD-2-Clause, see its README).
- **immudb source is BUSL-1.1.** Read it to learn formats; do not copy code
  from it into `src/` or `ship/`. The owner decided on 2026-11-15 that
  immu-sqlite may be published (plan, "Relicensing"). Spike and test code under
  `spike/` and `tests/` may import immudb as a Go module, because it is
  never shipped. `ship/` does not import any codenotary module.
- **Pinned versions:** immudb commit
  `2a8917177ffdc3831e7c7ce99e75874a8b216add`; SQLite 3.54.1, pinned in the
  Makefile. The supported SQLite floor is 3.37.0 (checked at registration).
- **The contract** (plan, "Data model"): one committed SQLite transaction is
  exactly one immudb transaction; publication covers committed transactions
  only. Any code that could split, merge or publish early is a bug.
- **Unsupported input fails loudly.** `immu_enable()` rejects tables outside
  the supported subset with a reason. Never silently accept and degrade.

## Layout

```
docs/plan.md             design, source of truth
docs/plan-changes.md     proposed plan changes with evidence (owner decides)
docs/decisions/          design decisions made by agents under delegation
docs/phaseN-results.md   per phase: what exists, evidence, not covered
docs/bench-results.md    benchmarks against SQLite and immudb, per phase
src/                     the extension and the verifier (development form)
src/vendor/micro-ecc/    vendored ECDSA P-256 (BSD-2-Clause)
tools/                   amalgamation generator, exported-symbol check
wasm/                    WebAssembly build: SQLite + immu-sqlite, host-supplied VFS (proposal 57)
ship/                    immu-ship, the Go sidecar that feeds an immudb replica
bindings/                thin Python and Node loaders (locate binary, load), Node probe
monitor/                 immu-monitor: live flow map of a database (file + in-app probe)
tests/                   C test suites; vectors under tests/vectors/,
                         wrapper matrix under tests/wrappers/, Go checks
                         under tests/immudb-verify/ and tests/ship-conformance/
bench/                   benchmark drivers (C for SQLite/immu-sqlite, Go for immudb)
examples/pharmacy/        example Node app: plain SQLite and immu-sqlite tables in one file
spike/                   Phase 0 gates and vector generators
build/                   everything generated (ignored by git)
Makefile
```

## Working rules

- Initialise git on first run if the folder is not a repository. Commit in
  small steps; one gate or one feature per commit.
- Every claim of "passes" needs the command that was run and its output in
  the matching `docs/phaseN-results.md` (benchmarks in
  `docs/bench-results.md`). Say plainly what was not tested.
- Byte formats are pinned by test vectors generated from immudb itself, never
  by reading the plan. Where the plan and immudb disagree, immudb wins and the
  disagreement is reported.
- Keep `docs/plan.md` unchanged unless asked. Propose changes in
  `docs/plan-changes.md` with the evidence.
- Tests must run with `make test` and need no network once dependencies are
  fetched. `make wrappers` (the language matrix, depends on installed
  runtimes), `make sanitize` and `make bench` are separate targets.
- After a phase or a performance change, benchmark against SQLite and
  immudb and record it in `docs/bench-results.md`.
