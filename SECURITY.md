<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Security policy

immu-sqlite exists to make tampering detectable, so a flaw that lets a
change go unnoticed, a forged proof pass verification, or a published state
be rolled back silently is a security vulnerability, even if nothing
crashes.

## Reporting a vulnerability

Please report privately through GitHub: on this repository's **Security**
tab, choose **Report a vulnerability**. Do not open a public issue for
anything in the list below.

Include what you can of: the version or commit, the platform and SQLite
version, a minimal database or SQL script that reproduces it, and what you
expected to be detected or rejected.

We aim to acknowledge a report within 3 working days and to agree on a
disclosure date with you once the impact is understood.

## In scope

- A change to a ledgered table, a shadow table or the tree that
  `immu_audit` does not report.
- A proof message that `immu_verify_*` or the C verifier (`immu_verify.c`)
  accepts although it does not answer the caller's question (wrong table,
  key, value, transaction or state).
- Publication of a transaction that was not committed durably, or a
  committed transaction split across or merged into immudb transactions
  (the contract in `docs/plan.md`, "Data model").
- A database file (triggers, views, schema) that makes the extension run
  admin or publication functions, or crash, when opened.
- Memory-safety bugs in the extension or the verifier, especially in the
  parsers of proof messages and states.
- `immu-ship` sending a replica anything other than the file's committed
  transactions, or not freezing on a fork.

## Out of scope

- An application that records false data: the ledger proves what was
  written, not that it was true.
- A complete rewrite or rollback of the file when no state was ever held
  outside it: see "Threat model and anchoring" in `docs/plan.md`.
- Settings the documentation tells you not to use (for example
  `synchronous = NORMAL`, which the extension refuses).
- Vulnerabilities in SQLite or immudb themselves: report those upstream.

## Supported versions

Until 1.0, only the latest commit on the default branch receives fixes.
