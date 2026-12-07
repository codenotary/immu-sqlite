<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Documentation

## Using immu-sqlite

| Document | What it is for |
| --- | --- |
| [`../README.md`](../README.md) | Build, quick start, loading from each language, performance, limits |
| [`operating-notes.md`](operating-notes.md) | Running under concurrent writers: checkpoints, one writer, `temp_store` |
| [`how-it-works.svg`](how-it-works.svg) | One-page picture of the write path |
| [`bench-results.md`](bench-results.md), [`benchmark.html`](benchmark.html) | Measurements against SQLite and immudb |
| [`../monitor/README.md`](../monitor/README.md) | `immu-monitor`, the live troubleshooting view |
| [`releasing.md`](releasing.md) | Publishing to npm, PyPI and GitHub Releases |
| [`../examples/pharmacy/README.md`](../examples/pharmacy/README.md) | An example app with plain SQLite and immu-sqlite tables in one file |

## Design

| Document | What it is for |
| --- | --- |
| [`plan.md`](plan.md) | The design and its source of truth: data model, schema, formats, SQL API, proofs, threat model |
| [`decisions/`](decisions/) | Design decisions with options, arguments and evidence |
| [`plan-changes.md`](plan-changes.md) | Proposed and applied changes to the design, with evidence |

## Project history and evidence

These record how each phase was built and tested, with the commands that
were run and their output. They are kept for traceability; you do not need
them to use the extension.

| Document | What it is for |
| --- | --- |
| `phase0.md`, `phase0-results.md` | Phase 0: the design gates (replication, boundaries, publication, triggers) |
| `phase1-progress.md` | Phase 1: the ledger core |
| `phase2-results.md` to `phase5-results.md` | Phases 2 to 5: tables and schema changes, proofs, replication, index, packaging |
| `phase6-release.md`, `phase6-soak.md`, `phase6-results.md` | Phase 6: the release checklist, the soak design and their results |
