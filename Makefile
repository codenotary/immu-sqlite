# SPDX-License-Identifier: AGPL-3.0-only

# Pinned versions
IMMUDB_COMMIT := 2a8917177ffdc3831e7c7ce99e75874a8b216add
# SQLite amalgamation 3.54.1 (2026-10-16), SHA3-256 as published on sqlite.org.
SQLITE_VERSION := 3540100
SQLITE_YEAR    := 2026
SQLITE_SHA3    := 92281c86e2957f9b9305890f9ac04204caa7b677cc868dc326d942689df28e30
SQLITE_DIR     := build/sqlite-amalgamation-$(SQLITE_VERSION)

GO    ?= go
BUILD := build

IMMUDB_SRC := $(BUILD)/immudb-src
IMMUDB_BIN := $(BUILD)/bin/immudb


.PHONY: p256 ecdsa-vectors adopt sanitize index index-cachecheck group-commit ship ship-unit ship-conformance ship-e2e test unit ledger ledger-smallcache proofs verify sql enable inspect transport bench bench-smoke vectors vectors-check replicate-check gate-a gate-b gate-idx gate-c gate-d gate-e immudb sqlite clean

# The extension on its own: every suite that needs neither the immudb server
# nor immudb's Go code (no Go at all). IMMUDB=0 skips the steps that check
# proofs with immudb's Go verifier. make test runs everything.
IMMUDB ?= 1
.DEFAULT_GOAL := test
CORE_TESTS := unit p256 ledger ledger-smallcache proofs verify sql enable inspect transport adopt index index-cachecheck group-commit gate-c gate-d gate-e test-dist
.PHONY: test-core
test-core:
	$(MAKE) IMMUDB=0 $(CORE_TESTS)
	@echo "test-core: passed (immudb comparisons skipped; make test runs them)"

test: unit p256 ledger ledger-smallcache proofs verify sql enable inspect transport adopt index index-cachecheck group-commit ship-unit ship-conformance ship-e2e vectors-check replicate-check gate-a gate-b gate-idx gate-c gate-d gate-e bench-smoke

# Everything that needs the network, once: the pinned SQLite amalgamation,
# the pinned immudb server and every Go module the tests and tools use.
# After this, make test runs offline (its Go steps use GOPROXY=off).
GO_MODULES := ship tests/ship-conformance tests/immudb-verify tests/ecdsa-vectors \
  spike/vectors spike/vectors/smt spike/replicate bench/immudb bench/replication bench/soak/oracle bench/p6/goecdsa
.PHONY: deps
deps: sqlite immudb
	for m in $(GO_MODULES); do (cd $$m && $(GO) mod download) || exit 1; done

# immudb server at the pinned commit, built from a clone so immudb's own
# go.mod applies. Needs network once (clone and module download).
$(IMMUDB_SRC):
	git clone -q https://github.com/codenotary/immudb.git $(IMMUDB_SRC)
	cd $(IMMUDB_SRC) && git checkout -q $(IMMUDB_COMMIT)

$(IMMUDB_BIN): | $(IMMUDB_SRC)
	cd $(IMMUDB_SRC) && test "$$(git rev-parse HEAD)" = "$(IMMUDB_COMMIT)" && \
	  $(GO) build -o ../bin/immudb ./cmd/immudb

immudb: $(IMMUDB_BIN)

# Pinned SQLite amalgamation, hash-checked. Needs network once.
$(SQLITE_DIR)/sqlite3.c:
	mkdir -p $(BUILD)/sqlite-dl
	curl -sfo $(BUILD)/sqlite-dl/sqlite.zip https://www.sqlite.org/$(SQLITE_YEAR)/sqlite-amalgamation-$(SQLITE_VERSION).zip
	test "$$(python3 -I -c "import hashlib;print(hashlib.sha3_256(open('$(BUILD)/sqlite-dl/sqlite.zip','rb').read()).hexdigest())")" = "$(SQLITE_SHA3)"
	cd $(BUILD) && unzip -qo sqlite-dl/sqlite.zip
	touch $@

sqlite: $(SQLITE_DIR)/sqlite3.c

CC     ?= cc
CFLAGS ?= -std=c99 -O1 -g -Wall -Wextra
SQLITE_DEFS := -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION

$(BUILD)/sqlite3.o: $(SQLITE_DIR)/sqlite3.c
	$(CC) -O2 $(SQLITE_DEFS) -c $< -o $@

# Gate C: committed-only publication.
$(BUILD)/test_publication: spike/publication/pub.c spike/publication/pub.h spike/publication/test_publication.c $(BUILD)/sqlite3.o
	$(CC) $(CFLAGS) -I$(SQLITE_DIR) -Ispike/publication spike/publication/pub.c spike/publication/test_publication.c $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

gate-c: $(BUILD)/test_publication
	rm -rf $(BUILD)/gateC && mkdir -p $(BUILD)/gateC
	$(BUILD)/test_publication $(BUILD)/gateC

# Gate A steps 2-7: replicate hand-built transactions into a real server,
# restart, promote, write, VerifyRow. Local only: server on 127.0.0.1:3323.
gate-a: $(IMMUDB_BIN)
	rm -f $(BUILD)/gateA-immudb.log
	cd spike/replicate && $(GO) run ./cmd/drive -gate a -immudb ../../$(IMMUDB_BIN) -data ../../$(BUILD)/gateA-data

# Gate B: as gate-a with entries in key order and a 33-byte extra; then the
# exploratory variant with extra wrapped as immudb request metadata.
gate-b: $(IMMUDB_BIN)
	cd spike/replicate && $(GO) run ./cmd/drive -gate b -immudb ../../$(IMMUDB_BIN) -data ../../$(BUILD)/gateB-data
	cd spike/replicate && $(GO) run ./cmd/drive -gate bmeta -immudb ../../$(IMMUDB_BIN) -data ../../$(BUILD)/gateBmeta-data

# Phase 4 index (decision 5): key order and extra = one schema.Metadata entry
# "immu.idx" with the index root from the Go reference SMT; replicate,
# restart, promote, VerifyRow / VerifiedTxByID, select _tx_metadata. Run twice:
# plain, then with the server's request-metadata logging on. Port 3326.
gate-idx: $(IMMUDB_BIN)
	rm -f $(BUILD)/gateIdx-immudb.log
	cd spike/replicate && $(GO) run ./cmd/drive -gate idx -port 3326 -immudb ../../$(IMMUDB_BIN) -data ../../$(BUILD)/gateIdx-data
	cd spike/replicate && $(GO) run ./cmd/drive -gate idx -reqmeta -port 3326 -immudb ../../$(IMMUDB_BIN) -data ../../$(BUILD)/gateIdxMeta-data

# Regenerate tests/vectors from immudb (Gate F, plus the Phase 2 files
# keyorder.json, sql2.json, sql2_keyorder.json and proofs2.json; one run
# writes all of them).
vectors:
	cd spike/vectors && $(GO) run . -out ../../tests/vectors
	cp spike/vectors/test-signing-key.pub.pem tests/vectors/

# Gate F pass check: two fresh runs agree with each other and with the
# committed vectors. state_signature.json is randomised by design and skipped.
vectors-check:
	rm -rf $(BUILD)/vec-a $(BUILD)/vec-b
	cd spike/vectors && $(GO) run . -out ../../$(BUILD)/vec-a && $(GO) run . -out ../../$(BUILD)/vec-b
	for f in transactions proofs state keyorder_extra keyorder sql2 sql2_keyorder proofs2 smt index_extra; do \
	  cmp $(BUILD)/vec-a/$$f.json $(BUILD)/vec-b/$$f.json && \
	  cmp $(BUILD)/vec-a/$$f.json tests/vectors/$$f.json || exit 1; \
	done
	@echo "vectors-check: deterministic and matching tests/vectors"

# Gates A and B step 1: hand-built transactions match the vectors byte for byte.
replicate-check:
	cd spike/replicate && $(GO) run ./cmd/check -gate a -vectors ../../tests/vectors
	cd spike/replicate && $(GO) run ./cmd/check -gate b -vectors ../../tests/vectors
	cd spike/replicate && $(GO) run ./cmd/check -gate idx -vectors ../../tests/vectors

clean:
	rm -rf $(BUILD)/vec-a $(BUILD)/vec-b $(BUILD)/vec1 $(BUILD)/vec2

# Gate D: transaction boundary detection: the data-version mechanism the plan
# now uses, and the original hook mechanism. Fails if either fails.
$(BUILD)/test_boundary: spike/boundary/boundary.c spike/boundary/boundary.h spike/boundary/test_boundary.c $(BUILD)/sqlite3.o
	$(CC) $(CFLAGS) -I$(SQLITE_DIR) -Ispike/boundary spike/boundary/boundary.c spike/boundary/test_boundary.c $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

gate-d: $(BUILD)/test_boundary
	rm -rf $(BUILD)/gateD && mkdir -p $(BUILD)/gateD
	$(BUILD)/test_boundary $(BUILD)/gateD

# Gate E: REPLACE, foreign-key and ALTER cases as plain SQL against the pinned
# SQLite, run with a CLI built from the same amalgamation.
$(BUILD)/sqlite3-cli: $(SQLITE_DIR)/sqlite3.c $(BUILD)/sqlite3.o
	$(CC) -O1 $(SQLITE_DEFS) -I$(SQLITE_DIR) $(SQLITE_DIR)/shell.c $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

gate-e: $(BUILD)/sqlite3-cli
	spike/sqlite-cases/run.sh $(CURDIR)/$(BUILD)/sqlite3-cli $(CURDIR)/$(BUILD)/gateE

# ---- Phase 1: the extension and verifier (src/) ----------------------------
SRC_CFLAGS := -std=c99 -pedantic -O1 -g -Wall -Wextra -Werror

$(BUILD)/vectors.h: tests/gen_vectors.py $(wildcard tests/vectors/*.json)
	mkdir -p $(BUILD)
	python3 -I tests/gen_vectors.py tests/vectors $@

$(BUILD)/test_hash: src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h tests/test_hash.c $(BUILD)/vectors.h $(wildcard src/vendor/micro-ecc/*)
	$(CC) $(SRC_CFLAGS) -Isrc -I$(BUILD) src/immu_verify.c tests/test_hash.c -o $@ $(LDLIBS)

# The same tests again with the portable SHA-256 forced, so both
# implementations stay covered on machines with SHA-256 instructions.
$(BUILD)/test_hash_portable: src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h tests/test_hash.c $(BUILD)/vectors.h $(wildcard src/vendor/micro-ecc/*)
	$(CC) $(SRC_CFLAGS) -DIMMU_PORTABLE_SHA256 -Isrc -I$(BUILD) src/immu_verify.c tests/test_hash.c -o $@ $(LDLIBS)

unit: $(BUILD)/test_hash $(BUILD)/test_hash_portable
	$(BUILD)/test_hash
	$(BUILD)/test_hash_portable

# ECDSA P-256 verification (src/immu_p256.c): Go's verdicts on
# tests/vectors/ecdsa_p256.tsv through every path, arithmetic and a
# differential run against micro-ecc, in the 64-bit and the portable 32-bit
# limb build; and the generated comb table regenerates byte for byte.
P256_VECTORS := tests/vectors/ecdsa_p256.tsv
$(BUILD)/test_p256: tests/test_p256.c src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h $(wildcard src/vendor/micro-ecc/*)
	mkdir -p $(BUILD)
	$(CC) -std=c99 -pedantic -O2 -g -Wall -Wextra -Werror -Isrc tests/test_p256.c -o $@ $(LDLIBS)

$(BUILD)/test_p256_portable: tests/test_p256.c src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h $(wildcard src/vendor/micro-ecc/*)
	mkdir -p $(BUILD)
	$(CC) -std=c99 -pedantic -O2 -g -Wall -Wextra -Werror -DIMMU_P256_PORTABLE -Isrc tests/test_p256.c -o $@ $(LDLIBS)

p256: $(BUILD)/test_p256 $(BUILD)/test_p256_portable
	$(BUILD)/test_p256 $(P256_VECTORS) 3000
	$(BUILD)/test_p256_portable $(P256_VECTORS) 1000
	python3 -I tools/gen_p256_table.py $(BUILD)/immu_p256_table.h
	cmp $(BUILD)/immu_p256_table.h src/immu_p256_table.h
	@echo "p256: table regenerates identically"

# Regenerate tests/vectors/ecdsa_p256.tsv (Go standard library only; random
# keys, so the file changes every run).
ecdsa-vectors:
	cd tests/ecdsa-vectors && GOPROXY=off $(GO) run . -out ../vectors/ecdsa_p256.tsv

$(BUILD)/test_ledger: src/immu.c src/immu_inspect.c src/immu_index.c src/immu.h src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h $(wildcard src/vendor/micro-ecc/*) tests/test_ledger.c $(BUILD)/vectors.h $(BUILD)/sqlite3.o
	$(CC) $(SRC_CFLAGS) -DSQLITE_CORE -Isrc -I$(BUILD) -I$(SQLITE_DIR) src/immu.c src/immu_verify.c tests/test_ledger.c $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

ledger: $(BUILD)/test_ledger
	rm -rf $(BUILD)/ledger && mkdir -p $(BUILD)/ledger
	$(BUILD)/test_ledger $(BUILD)/ledger

# ---- Benchmark: SQLite, immu-sqlite, immudb (bench/) --------------------------
# Not part of `make test` except the smoke run. BENCH_REPS repetitions, median
# reported; driver flags via BENCH_ARGS. 200,000 reads: at the drivers' default of
# 10,000 a SQLite read phase lasts ~10 ms and is dominated by CPU state.
BENCH_REPS ?= 3
BENCH_ARGS ?= -reads 200000

$(BUILD)/bench_sqlite: bench/sqlite/bench.c src/immu.c src/immu_inspect.c src/immu_index.c src/immu.h src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h $(BUILD)/sqlite3.o
	$(CC) -std=c99 -O2 -g -Wall -Wextra -Werror -DSQLITE_CORE -Isrc -I$(SQLITE_DIR) src/immu.c src/immu_verify.c bench/sqlite/bench.c $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

# TPC-C-style OLTP driver (HammerDB TPROC-C shape), SQLite vs immu-sqlite.
$(BUILD)/bench_tpcc: bench/tpcc/tpcc.c src/immu.c src/immu_inspect.c src/immu_index.c src/immu.h src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h $(BUILD)/sqlite3.o
	$(CC) -std=c99 -O2 -g -Wall -Wextra -Werror -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -DSQLITE_CORE -Isrc -I$(SQLITE_DIR) src/immu.c src/immu_verify.c bench/tpcc/tpcc.c $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

$(BUILD)/bench/immudb-bench: bench/immudb/main.go bench/immudb/go.mod bench/immudb/go.sum
	mkdir -p $(BUILD)/bench
	cd bench/immudb && $(GO) build -o ../../$@ .

bench: $(BUILD)/bench_sqlite $(BUILD)/bench/immudb-bench $(IMMUDB_BIN)
	bench/run.sh $(BUILD)/bench $(BENCH_REPS) $(BENCH_ARGS)
	@cat $(BUILD)/bench/report.md

# Tiny run so the drivers and their sanity checks keep working.
bench-smoke: $(BUILD)/bench_sqlite $(BUILD)/bench/immudb-bench $(IMMUDB_BIN)
	bench/run.sh $(BUILD)/bench-smoke 1 -n1 20 -batches 3 -batch-size 10 -reads 50 -proofs 50

# Phase 6 soak driver (docs/phase6-soak.md section 1). Threads need a SQLite
# built with SQLITE_THREADSAFE=1, so the soak links its own object, not
# $(BUILD)/sqlite3.o (THREADSAFE=0).
.PHONY: soak-build soak-selftest
$(BUILD)/soak/sqlite3-mt.o: $(SQLITE_DIR)/sqlite3.c
	mkdir -p $(BUILD)/soak
	$(CC) -O2 -DSQLITE_THREADSAFE=1 -DSQLITE_OMIT_LOAD_EXTENSION -c $< -o $@

$(BUILD)/soak/soakd: bench/soak/soakd.c src/immu.c src/immu_inspect.c src/immu_index.c src/immu.h src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h $(BUILD)/soak/sqlite3-mt.o
	mkdir -p $(BUILD)/soak
	$(CC) -std=c99 -O2 -g -Wall -Wextra -Werror -DSQLITE_CORE -Isrc -I$(SQLITE_DIR) src/immu.c src/immu_verify.c bench/soak/soakd.c $(BUILD)/soak/sqlite3-mt.o -lpthread -o $@ $(LDLIBS)

$(BUILD)/soak/verifier: bench/soak/verifier.c src/immu.c src/immu_inspect.c src/immu_index.c src/immu.h src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h $(BUILD)/soak/sqlite3-mt.o
	mkdir -p $(BUILD)/soak
	$(CC) -std=c99 -O2 -g -Wall -Wextra -Werror -DSQLITE_CORE -Isrc -I$(SQLITE_DIR) src/immu.c src/immu_verify.c bench/soak/verifier.c $(BUILD)/soak/sqlite3-mt.o -lpthread -o $@ $(LDLIBS)

# Go oracle checker; links the extension through cgo (no network: GOPROXY=off).
$(BUILD)/soak/oracle: $(SQLITE_DIR)/sqlite3.c src/immu.c src/immu_inspect.c src/immu_index.c src/immu.h src/immu_verify.c src/immu_verify.h $(shell find bench/soak/oracle -name '*.go' -o -name '*.c' -o -name 'go.*')
	mkdir -p $(BUILD)/soak
	cd bench/soak/oracle && $(SHIP_ENV) $(GO) build -o ../../../$@ .

soak-build: $(BUILD)/soak/soakd $(BUILD)/soak/verifier $(BUILD)/soak/oracle

# Self-tests of the soak harness (oracle and verifier negative cases).
soak-selftest: soak-build
	sh bench/soak/oracle/selftest.sh
	sh bench/soak/verifier_selftest.sh

# Phase 1 exit test: proofs from the extension, checked by immudb's own,
# unmodified verification functions (tests/immudb-verify, Go). Also re-checks
# the verifier against immudb's own vectors so it cannot silently weaken.
$(BUILD)/test_proofs: src/immu.c src/immu_inspect.c src/immu_index.c src/immu.h src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h $(wildcard src/vendor/micro-ecc/*) tests/test_proofs.c $(BUILD)/sqlite3.o
	$(CC) $(SRC_CFLAGS) -DSQLITE_CORE -Isrc -I$(SQLITE_DIR) src/immu.c src/immu_verify.c tests/test_proofs.c $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

proofs: $(BUILD)/test_proofs
	rm -rf $(BUILD)/proofs && mkdir -p $(BUILD)/proofs
	$(BUILD)/test_proofs $(BUILD)/proofs $(BUILD)/proofs/proofs.json
	@if [ "$(IMMUDB)" = 0 ]; then echo "proofs: immudb's Go verifier skipped (IMMUDB=0)"; else \
	  cd tests/immudb-verify && $(GO) run . -vectors ../vectors | tail -1 && $(GO) run . ../../$(BUILD)/proofs/proofs.json; fi

# The C verifier contract (src/immu_verify.c): every proof from `make proofs`
# and immudb's own vectors, plus tampered and synthetic cases. -O2: the run
# is dominated by ECDSA verification.
$(BUILD)/test_verify: src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h tests/test_verify.c tests/gen_proof_vectors.py $(wildcard src/vendor/micro-ecc/*) proofs
	python3 -I tests/gen_proof_vectors.py $(BUILD)/proof_vectors.h tests/vectors $(BUILD)/proofs/proofs.json
	$(CC) -std=c99 -pedantic -O2 -g -Wall -Wextra -Werror -Isrc -I$(BUILD) src/immu_verify.c tests/test_verify.c -o $@ $(LDLIBS)

verify: $(BUILD)/test_verify
	$(BUILD)/test_verify

# Phase 2 exit test: immudb's vector scripts through the SQL layer produce
# immudb's own transactions, byte for byte (entries and Alh).
$(BUILD)/test_sql: src/immu.c src/immu_inspect.c src/immu_index.c src/immu.h src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h tests/test_sql.c $(BUILD)/vectors.h $(BUILD)/sqlite3.o
	$(CC) $(SRC_CFLAGS) -DSQLITE_CORE -Isrc -I$(BUILD) -I$(SQLITE_DIR) src/immu.c src/immu_verify.c tests/test_sql.c $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

sql: $(BUILD)/test_sql
	rm -rf $(BUILD)/sql && mkdir -p $(BUILD)/sql
	$(BUILD)/test_sql $(BUILD)/sql

# The ledger tests again with a 2-statement cache: covers statements that are
# prepared and finalized per use (a recursion bug there once hung).
$(BUILD)/test_ledger_smallcache: src/immu.c src/immu_inspect.c src/immu_index.c src/immu.h src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h tests/test_ledger.c $(BUILD)/vectors.h $(BUILD)/sqlite3.o
	$(CC) $(SRC_CFLAGS) -DSQLITE_CORE -DIMMU_STMT_CACHE=2 -Isrc -I$(BUILD) -I$(SQLITE_DIR) src/immu.c src/immu_verify.c tests/test_ledger.c $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

ledger-smallcache: $(BUILD)/test_ledger_smallcache
	rm -rf $(BUILD)/ledger-sc && mkdir -p $(BUILD)/ledger-sc
	$(BUILD)/test_ledger_smallcache $(BUILD)/ledger-sc

# Phase 2: immu_enable / backfill / disable / alter behaviour and rejections.
$(BUILD)/test_enable: src/immu.c src/immu_inspect.c src/immu_index.c src/immu.h src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h tests/test_enable.c $(BUILD)/sqlite3.o
	$(CC) $(SRC_CFLAGS) -DSQLITE_CORE -Isrc -I$(SQLITE_DIR) src/immu.c src/immu_verify.c tests/test_enable.c $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

enable: $(BUILD)/test_enable
	rm -rf $(BUILD)/enable && mkdir -p $(BUILD)/enable
	$(BUILD)/test_enable $(BUILD)/enable

# Phase 2: immu_history and immu_audit, including every tamper case of the
# threat model.
$(BUILD)/test_inspect: src/immu.c src/immu_inspect.c src/immu_index.c src/immu.h src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h tests/test_inspect.c $(BUILD)/sqlite3.o
	$(CC) $(SRC_CFLAGS) -DSQLITE_CORE -Isrc -I$(SQLITE_DIR) src/immu.c src/immu_verify.c tests/test_inspect.c $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

inspect: $(BUILD)/test_inspect
	rm -rf $(BUILD)/inspect && mkdir -p $(BUILD)/inspect
	$(BUILD)/test_inspect $(BUILD)/inspect

# Phase 5: adoption API (registration without clientdata, SQLite floor,
# idempotent setup, DIRECTONLY, synchronous, structure check, immu_check,
# signing from SQL, SQL verify functions, key limit). The second binary is
# built with a floor above this SQLite and checks the refusal.
$(BUILD)/test_adopt: src/immu.c src/immu_inspect.c src/immu_index.c src/immu.h src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h tests/test_adopt.c $(BUILD)/sqlite3.o
	$(CC) $(SRC_CFLAGS) -DSQLITE_CORE -Isrc -I$(SQLITE_DIR) src/immu.c src/immu_verify.c tests/test_adopt.c $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

$(BUILD)/test_adopt_oldsqlite: src/immu.c src/immu_inspect.c src/immu_index.c src/immu.h src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h tests/test_adopt.c $(BUILD)/sqlite3.o
	$(CC) $(SRC_CFLAGS) -DSQLITE_CORE -DIMMU_SQLITE_MIN=99000000 -DIMMU_SQLITE_MIN_TEST=99000000 -Isrc -I$(SQLITE_DIR) src/immu.c src/immu_verify.c tests/test_adopt.c $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

adopt: $(BUILD)/test_adopt $(BUILD)/test_adopt_oldsqlite
	rm -rf $(BUILD)/adopt && mkdir -p $(BUILD)/adopt
	$(BUILD)/test_adopt $(BUILD)/adopt
	$(BUILD)/test_adopt_oldsqlite $(BUILD)/adopt

# AddressSanitizer + UndefinedBehaviorSanitizer over the extension suites
# (phase5.md §7 asks CI for it). Not part of `make test`: it rebuilds every
# suite. The pinned SQLite object is not instrumented.
SAN_FLAGS := -std=c99 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined
SAN_TESTS := ledger sql enable inspect transport adopt proofs

sanitize: $(BUILD)/sqlite3.o $(BUILD)/vectors.h $(BUILD)/index_vectors.h
	mkdir -p $(BUILD)/san
	for t in $(SAN_TESTS); do \
	  $(CC) $(SAN_FLAGS) -DSQLITE_CORE -Isrc -I$(BUILD) -I$(SQLITE_DIR) src/immu.c src/immu_verify.c tests/test_$$t.c \
	    $(BUILD)/sqlite3.o -o $(BUILD)/san/test_$$t $(LDLIBS) || exit 1; done
	$(CC) $(SAN_FLAGS) -DSQLITE_CORE -Isrc -I$(BUILD) -I$(SQLITE_DIR) src/immu_verify.c tests/test_index.c \
	  $(BUILD)/sqlite3.o -o $(BUILD)/san/test_index $(LDLIBS)
	$(CC) $(SAN_FLAGS) -DSQLITE_CORE -Isrc -Itests -I$(SQLITE_DIR) $(GC_SRCS) $(BUILD)/sqlite3.o -o $(BUILD)/san/test_crash_gc $(LDLIBS)
	$(CC) $(SAN_FLAGS) -Isrc tests/test_p256.c -o $(BUILD)/san/test_p256 $(LDLIBS)
	$(CC) $(SAN_FLAGS) -DIMMU_P256_PORTABLE -Isrc tests/test_p256.c -o $(BUILD)/san/test_p256_portable $(LDLIBS)
	rm -rf $(BUILD)/san/run && mkdir -p $(addprefix $(BUILD)/san/run/,$(SAN_TESTS) index)
	for t in ledger sql enable inspect transport adopt index; do \
	  ASAN_OPTIONS=detect_leaks=0 $(BUILD)/san/test_$$t $(BUILD)/san/run/$$t || exit 1; done
	ASAN_OPTIONS=detect_leaks=0 $(BUILD)/san/test_proofs $(BUILD)/san/run/proofs $(BUILD)/san/run/proofs/proofs.json
	ASAN_OPTIONS=detect_leaks=0 $(BUILD)/san/test_crash_gc $(BUILD)/san/run/group-commit --basic --index --autockpt 40 --txns 25 --seeds 4
	ASAN_OPTIONS=detect_leaks=0 $(BUILD)/san/test_p256 $(P256_VECTORS) 300
	ASAN_OPTIONS=detect_leaks=0 $(BUILD)/san/test_p256_portable $(P256_VECTORS) 100
	@echo "sanitize: ASan+UBSan clean"

# Phase 3: transport support in the extension (head, recorded states, freeze).
$(BUILD)/test_transport: src/immu.c src/immu_inspect.c src/immu_index.c src/immu.h src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h tests/test_transport.c $(BUILD)/sqlite3.o
	$(CC) $(SRC_CFLAGS) -DSQLITE_CORE -Isrc -I$(SQLITE_DIR) src/immu.c src/immu_verify.c tests/test_transport.c $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

transport: $(BUILD)/test_transport
	rm -rf $(BUILD)/transport && mkdir -p $(BUILD)/transport
	$(BUILD)/test_transport $(BUILD)/transport

# Plan-change 52: group commit (docs/decisions/group-commit.md). The functions
# and their refusals, then the crash test: one recorded run per line, and for
# every write, truncate and sync of it the files a disk could hold after a
# power loss there (tests/crash_vfs.c). "full" is the model's control (no
# deferral: nothing may be lost). The last two lines are negative controls
# and pass only if the violation is found: acknowledging before immu_flush(),
# and a build without the sync before publication.
GC_DEPS := src/immu.c src/immu_inspect.c src/immu_index.c src/immu.h src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h tests/crash_vfs.c tests/crash_vfs.h tests/test_crash_gc.c $(BUILD)/sqlite3.o
GC_SRCS := src/immu.c src/immu_verify.c tests/crash_vfs.c tests/test_crash_gc.c
GC_TXNS ?= 50
GC_SEEDS ?= 4

$(BUILD)/test_crash_gc: $(GC_DEPS)
	$(CC) $(SRC_CFLAGS) -DSQLITE_CORE -Isrc -Itests -I$(SQLITE_DIR) $(GC_SRCS) $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

$(BUILD)/test_crash_gc_nosync: $(GC_DEPS)
	$(CC) $(SRC_CFLAGS) -DSQLITE_CORE -DIMMU_TEST_NO_PUBLICATION_SYNC -Isrc -Itests -I$(SQLITE_DIR) $(GC_SRCS) $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

group-commit: $(BUILD)/test_crash_gc $(BUILD)/test_crash_gc_nosync
	rm -rf $(BUILD)/group-commit && mkdir -p $(BUILD)/group-commit
	$(BUILD)/test_crash_gc $(BUILD)/group-commit --basic --mode defer --txns $(GC_TXNS) --seeds $(GC_SEEDS)
	$(BUILD)/test_crash_gc $(BUILD)/group-commit --mode defer --index --autockpt 40 --txns $(GC_TXNS) --seeds $(GC_SEEDS)
	$(BUILD)/test_crash_gc $(BUILD)/group-commit --mode full --autockpt 40 --txns $(GC_TXNS) --seeds $(GC_SEEDS)
	$(BUILD)/test_crash_gc $(BUILD)/group-commit --mode ackfirst --expect flush --autockpt 40 --txns $(GC_TXNS) --seeds $(GC_SEEDS)
	$(BUILD)/test_crash_gc_nosync $(BUILD)/group-commit --mode defer --expect pub --autockpt 40 --txns $(GC_TXNS) --seeds $(GC_SEEDS)
	@echo "group-commit: no violation in the design, both negative controls caught"

# Phase 4: current-value index, against the reference vectors (smt.json,
# index_extra.json). test_index.c includes src/immu.c itself.
$(BUILD)/index_vectors.h: tests/gen_index_vectors.py tests/vectors/smt.json tests/vectors/index_extra.json
	mkdir -p $(BUILD)
	python3 -I tests/gen_index_vectors.py tests/vectors $@

$(BUILD)/test_index: src/immu.c src/immu_index.c src/immu_inspect.c src/immu_index.c src/immu.h src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h tests/test_index.c $(BUILD)/index_vectors.h $(BUILD)/sqlite3.o
	$(CC) $(SRC_CFLAGS) -DSQLITE_CORE -Isrc -I$(BUILD) -I$(SQLITE_DIR) src/immu_verify.c tests/test_index.c $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

index: $(BUILD)/test_index
	rm -rf $(BUILD)/index && mkdir -p $(BUILD)/index
	$(BUILD)/test_index $(BUILD)/index

# Plan-change 55: the index suite again with every hit of the decoded-chunk
# cache checked against a fresh decode (SQLITE_CORRUPT on a difference).
$(BUILD)/test_index_cachecheck: src/immu.c src/immu_index.c src/immu_inspect.c src/immu.h src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h tests/test_index.c $(BUILD)/index_vectors.h $(BUILD)/sqlite3.o
	$(CC) $(SRC_CFLAGS) -DIMMU_IDX_CACHE_CHECK -DSQLITE_CORE -Isrc -I$(BUILD) -I$(SQLITE_DIR) src/immu_verify.c tests/test_index.c $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

index-cachecheck: $(BUILD)/test_index_cachecheck
	rm -rf $(BUILD)/index-cc && mkdir -p $(BUILD)/index-cc
	$(BUILD)/test_index_cachecheck $(BUILD)/index-cc

# ---- Phase 3: immu-ship (ship/), Go + cgo; no network after modules are cached ----
# Go's build cache does not track src/*.c included from ship/ledger, so their
# checksum goes into CGO_CFLAGS (part of the cache key).
SHIP_HASH := $(shell cat src/immu.c src/immu_inspect.c src/immu_index.c src/immu.h src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h | cksum | cut -d' ' -f1)
SHIP_ENV  := GOPROXY=off CGO_CFLAGS="-O2 -DIMMU_SRC_HASH=$(SHIP_HASH)"
SHIP_BIN  := $(BUILD)/bin/immu-ship

$(SHIP_BIN): $(SQLITE_DIR)/sqlite3.c src/immu.c src/immu_inspect.c src/immu_index.c src/immu.h src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h $(shell find ship -name '*.go' -o -name '*.c' -o -name 'go.*')
	cd ship && $(SHIP_ENV) $(GO) build -o ../$@ ./cmd/immu-ship

ship: $(SHIP_BIN)

ship-unit: $(SQLITE_DIR)/sqlite3.c
	cd ship && $(SHIP_ENV) $(GO) vet ./... && $(SHIP_ENV) $(GO) test -count=1 ./...

# Hand-encoded messages vs immudb's generated types; ship/ imports no codenotary package.
ship-conformance: $(SQLITE_DIR)/sqlite3.c
	cd tests/ship-conformance && $(SHIP_ENV) $(GO) test -count=1 -v .

# End to end against the pinned server on 127.0.0.1:3325, exit cases (a)-(d).
ship-e2e: $(SHIP_BIN) $(IMMUDB_BIN)
	cd tests/ship-conformance && $(SHIP_ENV) SHIP_E2E_DIR=../../$(BUILD)/ship-e2e \
	  IMMUDB_BIN=../../$(IMMUDB_BIN) SHIP_BIN=../../$(SHIP_BIN) \
	  $(GO) test -count=1 -run TestE2E -v -timeout 20m .

# ---- Phase 5: distribution and the wrapper exit test (docs/decisions/phase5.md §1, §2, §7) ----
# Offline once the pinned SQLite is fetched. Generated files go to build/dist/
# and are not committed. `make test` includes test-dist; `make wrappers` is
# separate (it depends on runtimes installed outside this repository).
# The release version is defined once, in src/immu.h.
IMMU_VERSION := $(shell awk '/^.define IMMU_VERSION /{gsub(/"/,"",$$3); print $$3}' src/immu.h)
DIST := $(BUILD)/dist
DT   := $(BUILD)/dist-test
WRAP := $(BUILD)/wrappers
DIST_INPUTS := tools/amalgamate.py src/immu.c src/immu_inspect.c src/immu_index.c src/immu.h src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h $(wildcard src/vendor/micro-ecc/*)
DIST_CFLAGS := -std=c99 -pedantic -Wall -Wextra -Werror
# Exported symbols of the static amalgamation that may lack the immu_
# prefix. Empty: every exported symbol must be prefixed.
DIST_KNOWN_LEAKS :=

UNAME_S := $(shell uname -s)
# Libraries every linked test program needs. macOS links libm and pthreads
# by default; Linux needs them named (SQLite's shell uses ceil(), the soak
# programs use threads, sqlite3.o built with load_extension uses dlopen).
ifeq ($(UNAME_S),Darwin)
  LDLIBS :=
  # Binaries that load on macOS 11 and later, not only on the build machine's
  # version (the npm package and the wheels ship them).
  MACOSX_DEPLOYMENT_TARGET ?= 11.0
  export MACOSX_DEPLOYMENT_TARGET
else
  LDLIBS := -lm -lpthread -ldl
endif
ifeq ($(UNAME_S),Darwin)
  SOEXT := dylib
  LOADABLE_LDFLAGS := -dynamiclib -Wl,-exported_symbol,_sqlite3_immu_init
  NM_EXPORTS := nm -gU
else
  SOEXT := so
  LOADABLE_LDFLAGS := -shared -Wl,--version-script=tools/immu.map
  NM_EXPORTS := nm -D --defined-only
endif
LOADABLE := $(DIST)/immu.$(SOEXT)

.PHONY: amalgamation loadable test-dist dist-symbols old-headers dist wrappers

$(DIST)/.stamp: $(DIST_INPUTS)
	python3 -I tools/amalgamate.py amalgamate --src src --out $(DIST) --version $(IMMU_VERSION)
	touch $@

amalgamation: $(DIST)/.stamp
	@wc -lc $(DIST)/immu.c $(DIST)/immu.h $(DIST)/immu_verify.c $(DIST)/immu_verify.h

# Loadable extension from the amalgamation; only sqlite3_immu_init exported.
# The file must be called immu.* or libimmu.* (SQLite derives the entry point
# from the name, phase5.md §2).
$(LOADABLE): $(DIST)/.stamp $(SQLITE_DIR)/sqlite3.c tools/immu.map
	$(CC) $(DIST_CFLAGS) -O2 -fPIC -I$(SQLITE_DIR) -I$(DIST) $(DIST)/immu.c $(LOADABLE_LDFLAGS) -o $@
	@exports="$$($(NM_EXPORTS) $@ | awk '{print $$NF}' | tr '\n' ' ')"; echo "exported symbols: $$exports"; \
	  case "$$exports" in "_sqlite3_immu_init "|"sqlite3_immu_init ") ;; \
	  *) echo "loadable: exports must be exactly sqlite3_immu_init"; mv $@ $@.rejected; exit 1 ;; esac

loadable: $(LOADABLE)
	@ls -l $(LOADABLE)

# Every symbol the static amalgamation exports carries the immu_ / sqlite3_immu_ prefix.
dist-symbols: $(DIST)/.stamp $(SQLITE_DIR)/sqlite3.c
	mkdir -p $(DT)
	$(CC) $(DIST_CFLAGS) -O2 -DSQLITE_CORE -I$(SQLITE_DIR) -I$(DIST) -c $(DIST)/immu.c -o $(DT)/immu_static.o
	$(CC) $(DIST_CFLAGS) -O2 -I$(DIST) -c $(DIST)/immu_verify.c -o $(DT)/immu_verify.o
	sh tools/check_symbols.sh "$(DIST_KNOWN_LEAKS)" $(DT)/immu_static.o $(DT)/immu_verify.o

# The existing suites built from the generated files instead of src/: the
# extension tests from build/dist/immu.c (static), the verifier tests from the
# standalone build/dist/immu_verify.c, the proofs again through immudb's own
# verification code, both SHA-256 implementations, and the loadable build.
DT_EXT_TESTS := ledger sql enable inspect transport adopt proofs

$(DT)/test_%: tests/test_%.c $(DIST)/.stamp $(BUILD)/vectors.h $(BUILD)/sqlite3.o
	mkdir -p $(DT)
	$(CC) $(SRC_CFLAGS) -DSQLITE_CORE -I$(DIST) -I$(BUILD) -I$(SQLITE_DIR) $(DIST)/immu.c $< $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

$(DT)/test_ledger_smallcache: tests/test_ledger.c $(DIST)/.stamp $(BUILD)/vectors.h $(BUILD)/sqlite3.o
	mkdir -p $(DT)
	$(CC) $(SRC_CFLAGS) -DSQLITE_CORE -DIMMU_STMT_CACHE=2 -I$(DIST) -I$(BUILD) -I$(SQLITE_DIR) $(DIST)/immu.c tests/test_ledger.c $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

$(DT)/test_crash_gc: tests/test_crash_gc.c tests/crash_vfs.c tests/crash_vfs.h $(DIST)/.stamp $(BUILD)/sqlite3.o
	mkdir -p $(DT)
	$(CC) $(SRC_CFLAGS) -DSQLITE_CORE -I$(DIST) -Itests -I$(SQLITE_DIR) $(DIST)/immu.c tests/crash_vfs.c tests/test_crash_gc.c $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

# test_index.c includes immu.c itself; here that resolves to the amalgamation.
$(DT)/test_index: tests/test_index.c $(DIST)/.stamp $(BUILD)/index_vectors.h $(BUILD)/sqlite3.o
	mkdir -p $(DT)
	$(CC) $(SRC_CFLAGS) -DSQLITE_CORE -I$(DIST) -I$(BUILD) -I$(SQLITE_DIR) tests/test_index.c $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

# F2 (phase5.md §5): the extension without virtual tables (no statement
# cache, no table-valued functions) still builds strictly and passes the
# ledger tests.
$(DT)/test_ledger_novtab: tests/test_ledger.c $(DIST)/.stamp $(BUILD)/vectors.h $(BUILD)/sqlite3.o
	mkdir -p $(DT)
	$(CC) $(SRC_CFLAGS) -DSQLITE_CORE -DSQLITE_OMIT_VIRTUALTABLE -I$(DIST) -I$(BUILD) -I$(SQLITE_DIR) $(DIST)/immu.c tests/test_ledger.c $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

$(DT)/test_hash: tests/test_hash.c $(DIST)/.stamp $(BUILD)/vectors.h
	mkdir -p $(DT)
	$(CC) $(SRC_CFLAGS) -I$(DIST) -I$(BUILD) $(DIST)/immu_verify.c tests/test_hash.c -o $@ $(LDLIBS)

$(DT)/test_hash_portable: tests/test_hash.c $(DIST)/.stamp $(BUILD)/vectors.h
	mkdir -p $(DT)
	$(CC) $(SRC_CFLAGS) -DIMMU_PORTABLE_SHA256 -I$(DIST) -I$(BUILD) $(DIST)/immu_verify.c tests/test_hash.c -o $@ $(LDLIBS)

# Compile the amalgamation (static and loadable) against the oldest sqlite3.h
# on this machine: SQLite 3.43.2 in the macOS 15.4 command-line SDK. No 3.37
# headers are available offline (docs/phase5-results.md). SKIP elsewhere.
OLD_SQLITE_SYSROOT ?= /Library/Developer/CommandLineTools/SDKs/MacOSX15.4.sdk

old-headers: $(DIST)/.stamp
	@mkdir -p $(DT)
	@# Apple's sqlite3.h marks sqlite3_txn_state and sqlite3_changes64 as macOS
	@# 12.3+ (its first SQLite 3.37, the extension's floor), so this check builds
	@# for 12.3; the shipped library targets 11.0 and calls the host's SQLite.
	@if [ -f "$(OLD_SQLITE_SYSROOT)/usr/include/sqlite3.h" ]; then \
	  MACOSX_DEPLOYMENT_TARGET=12.3 $(CC) $(DIST_CFLAGS) -O1 -isysroot $(OLD_SQLITE_SYSROOT) -DSQLITE_CORE -I$(DIST) -c $(DIST)/immu.c -o $(DT)/old-static.o && \
	  MACOSX_DEPLOYMENT_TARGET=12.3 $(CC) $(DIST_CFLAGS) -O1 -isysroot $(OLD_SQLITE_SYSROOT) -I$(DIST) -c $(DIST)/immu.c -o $(DT)/old-loadable.o && \
	  echo "old-headers: build/dist/immu.c compiles (static and loadable) against" \
	    "$$(grep -m1 'define SQLITE_VERSION ' $(OLD_SQLITE_SYSROOT)/usr/include/sqlite3.h)"; \
	else echo "SKIP old-headers: no $(OLD_SQLITE_SYSROOT)/usr/include/sqlite3.h"; fi

test-dist: dist-symbols old-headers $(LOADABLE) $(DT)/test_hash $(DT)/test_hash_portable $(DT)/test_ledger_smallcache $(DT)/test_ledger_novtab $(DT)/test_index $(DT)/test_crash_gc $(addprefix $(DT)/test_,$(DT_EXT_TESTS))
	$(DT)/test_hash
	$(DT)/test_hash_portable
	rm -rf $(DT)/run && mkdir -p $(addprefix $(DT)/run/,$(DT_EXT_TESTS) ledger-sc ledger-novtab index)
	for t in ledger sql enable inspect transport adopt; do $(DT)/test_$$t $(DT)/run/$$t || exit 1; done
	$(DT)/test_ledger_smallcache $(DT)/run/ledger-sc
	$(DT)/test_ledger_novtab $(DT)/run/ledger-novtab
	$(DT)/test_index $(DT)/run/index
	$(DT)/test_crash_gc $(DT)/run/group-commit --basic --index --autockpt 40 --txns 20 --seeds 3
	$(DT)/test_proofs $(DT)/run/proofs $(DT)/run/proofs/proofs.json
	@if [ "$(IMMUDB)" = 0 ]; then echo "test-dist: immudb's Go verifier skipped (IMMUDB=0)"; else \
	  cd tests/immudb-verify && GOPROXY=off $(GO) run . ../../$(DT)/run/proofs/proofs.json; fi
	python3 -I tests/gen_proof_vectors.py $(DT)/proof_vectors.h tests/vectors $(DT)/run/proofs/proofs.json
	$(CC) -std=c99 -pedantic -O2 -g -Wall -Wextra -Werror -I$(DIST) -I$(DT) $(DIST)/immu_verify.c tests/test_verify.c -o $(DT)/test_verify $(LDLIBS)
	$(DT)/test_verify
	@echo "test-dist: the generated build/dist files pass the suites above"

test: test-dist

# ---- wrapper exit test (W1-W7, N1-N4) ----
# Pinned SQLite with loadable extensions enabled: a CLI with .load (W7) and a
# shared library for Bun's setCustomSQLite (W5).
$(WRAP)/sqlite3-loadext.o: $(SQLITE_DIR)/sqlite3.c
	mkdir -p $(WRAP)
	$(CC) -O2 -fPIC -c $< -o $@

$(WRAP)/sqlite3-load: $(WRAP)/sqlite3-loadext.o
	$(CC) -O1 -I$(SQLITE_DIR) $(SQLITE_DIR)/shell.c $< -o $@ $(LDLIBS)

$(WRAP)/libsqlite3.$(SOEXT): $(WRAP)/sqlite3-loadext.o
ifeq ($(UNAME_S),Darwin)
	$(CC) -dynamiclib $< -o $@ $(LDLIBS)
else
	$(CC) -shared $< -o $@ -lm
endif

# W1: static against the pinned amalgamation.
$(WRAP)/harness-c: tests/wrappers/c/harness.c $(DIST)/.stamp $(BUILD)/sqlite3.o
	mkdir -p $(WRAP)
	$(CC) $(DIST_CFLAGS) -O1 -DSQLITE_CORE -I$(DIST) -I$(SQLITE_DIR) tests/wrappers/c/harness.c $(DIST)/immu.c $(BUILD)/sqlite3.o -o $@ $(LDLIBS)

# W2 (macOS): static against Apple's system libsqlite3, the SDK's sqlite3.h
# (no -I for the pinned headers). sqlite3_auto_extension is deprecated there.
# W2b: the same for a macOS 15 deployment target, with every API newer than
# the target an error (P3 removed sqlite3_set_clientdata, macOS 26+).
$(WRAP)/harness-c-system: tests/wrappers/c/harness.c $(DIST)/.stamp
	mkdir -p $(WRAP)
	$(CC) $(DIST_CFLAGS) -Wno-deprecated-declarations -O1 -DSQLITE_CORE -I$(DIST) tests/wrappers/c/harness.c $(DIST)/immu.c -lsqlite3 -o $@ $(LDLIBS)

$(WRAP)/harness-c-system15: tests/wrappers/c/harness.c $(DIST)/.stamp
	mkdir -p $(WRAP)
	$(CC) $(DIST_CFLAGS) -Wno-deprecated-declarations -mmacosx-version-min=15.0 -Werror=unguarded-availability-new \
	  -O1 -DSQLITE_CORE -I$(DIST) tests/wrappers/c/harness.c $(DIST)/immu.c -lsqlite3 -o $@ $(LDLIBS)

$(WRAP)/wrapcheck: tests/wrappers/wrapcheck.c $(DIST)/.stamp
	mkdir -p $(WRAP)
	$(CC) $(DIST_CFLAGS) -O2 -DIMMU_EXPECT_VERSION='"$(IMMU_VERSION)"' -I$(DIST) tests/wrappers/wrapcheck.c $(DIST)/immu_verify.c -o $@ $(LDLIBS)

WRAP_BINS := $(LOADABLE) $(WRAP)/harness-c $(WRAP)/wrapcheck $(WRAP)/sqlite3-load $(WRAP)/libsqlite3.$(SOEXT)
ifeq ($(UNAME_S),Darwin)
  WRAP_BINS += $(WRAP)/harness-c-system $(WRAP)/harness-c-system15
endif

wrappers: $(WRAP_BINS)
	sh tests/wrappers/run.sh $(WRAP) $(LOADABLE)

# ---- release directory and tarball for this host (phase5.md §7) ----
DIST_OS   := $(shell uname -s | tr A-Z a-z)
DIST_ARCH := $(shell uname -m)
DIST_NAME := immu-sqlite-$(IMMU_VERSION)-$(DIST_OS)-$(DIST_ARCH)
DIST_PKG  := $(DIST)/$(DIST_NAME)

dist: $(DIST)/.stamp $(LOADABLE) test-dist
	rm -rf $(DIST_PKG) $(DIST_PKG).tar.gz
	mkdir -p $(DIST_PKG)
	cp $(DIST)/immu.c $(DIST)/immu.h $(DIST)/immu_verify.c $(DIST)/immu_verify.h $(DIST)/NOTICE $(LOADABLE) LICENSE README.md $(DIST_PKG)/
	python3 -I tools/amalgamate.py sbom --src src --version $(IMMU_VERSION) --sqlite-version $(SQLITE_VERSION) \
	  --out $(DIST_PKG)/sbom.spdx.json $(addprefix $(DIST_PKG)/,immu.c immu.h immu_verify.c immu_verify.h NOTICE LICENSE README.md immu.$(SOEXT))
	cd $(DIST_PKG) && shasum -a 256 immu.c immu.h immu_verify.c immu_verify.h NOTICE LICENSE README.md immu.$(SOEXT) sbom.spdx.json > SHA256SUMS
	cd $(DIST) && COPYFILE_DISABLE=1 tar -cf - $(DIST_NAME) | gzip -n > $(DIST_NAME).tar.gz
	@ls -l $(DIST_PKG) $(DIST_PKG).tar.gz

# ---- Example app: Corner Pharmacy (examples/pharmacy) ----------------------------
# Plain SQLite and immu-sqlite tables in one file, in one Node app, with the
# commands it runs and a read/write/proof benchmark. Node 22.13+; starts the
# app on http://127.0.0.1:5180 (LAN=1: also on the local network; the
# database stays on this machine).
.PHONY: example
example: $(LOADABLE)
	examples/pharmacy/run.sh $(if $(LAN),--lan)

# ---- WebAssembly build (needs Emscripten and Node; not part of make test) ----
include wasm/wasm.mk
