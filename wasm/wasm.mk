# SPDX-License-Identifier: AGPL-3.0-only
# WebAssembly build (wasm/README.md). Included by the top-level Makefile.
# Separate from `make test`, like `make wrappers`: it needs Emscripten (emcc)
# and Node 22.13 or later, which are installed outside this repository.
#
#   make wasm         build/wasm/immu-sqlite.wasm + the loader, from the amalgamation
#   make wasm-test    the wrapper scenario, native cross-checks and crash tests in Node
#   make wasm-suites  the C test suites themselves, compiled to WebAssembly

EMCC ?= emcc
NODE ?= node
WASM := $(BUILD)/wasm
WASM_SQLITE_DEFS := -DSQLITE_OS_OTHER=1 -DSQLITE_THREADSAFE=0 -DSQLITE_TEMP_STORE=3 -DSQLITE_OMIT_LOAD_EXTENSION
# The C stack. Emscripten's default of 64 KiB is too small: immu_enable with
# the index overflowed it, silently, into a "function signature mismatch".
WASM_STACK := 1048576
WASM_EXPORTS := _malloc,_free,_sqlite3_initialize,_sqlite3_errmsg,_sqlite3_close_v2,_sqlite3_prepare_v2,_sqlite3_finalize,_sqlite3_step,_sqlite3_bind_parameter_count,_sqlite3_bind_null,_sqlite3_bind_int64,_sqlite3_bind_double,_sqlite3_column_count,_sqlite3_column_name,_sqlite3_column_type,_sqlite3_column_int64,_sqlite3_column_double,_sqlite3_column_text,_sqlite3_column_blob,_sqlite3_column_bytes

.PHONY: wasm wasm-test wasm-suites

$(WASM)/sqlite3.o: $(SQLITE_DIR)/sqlite3.c
	mkdir -p $(WASM)
	$(EMCC) -O2 $(WASM_SQLITE_DEFS) -c $< -o $@

# The extension is compiled strictly, as everywhere else; SQLite is not.
$(WASM)/immu.o: $(DIST)/.stamp $(SQLITE_DIR)/sqlite3.c
	mkdir -p $(WASM)
	$(EMCC) $(DIST_CFLAGS) -O2 -DSQLITE_CORE -DIMMU_PORTABLE_SHA256 -DIMMU_OMIT_KEYGEN -I$(SQLITE_DIR) -I$(DIST) -c $(DIST)/immu.c -o $@

$(WASM)/immu_wasm.o: wasm/immu_wasm.c $(DIST)/.stamp $(SQLITE_DIR)/sqlite3.c
	mkdir -p $(WASM)
	$(EMCC) $(DIST_CFLAGS) -O2 -I$(SQLITE_DIR) -I$(DIST) -c $< -o $@

# The output name must end in .wasm: emcc picks the output kind from it.
# check-imports.mjs refuses any import the loader does not supply.
$(WASM)/immu-sqlite.wasm: $(WASM)/sqlite3.o $(WASM)/immu.o $(WASM)/immu_wasm.o wasm/check-imports.mjs
	$(EMCC) -O2 $(WASM)/sqlite3.o $(WASM)/immu.o $(WASM)/immu_wasm.o --no-entry -sSTANDALONE_WASM \
	  -sALLOW_MEMORY_GROWTH -sSTACK_SIZE=$(WASM_STACK) -sEXPORTED_FUNCTIONS=$(WASM_EXPORTS) -o $(WASM)/link.wasm
	$(NODE) wasm/check-imports.mjs $(WASM)/link.wasm
	mv $(WASM)/link.wasm $@

wasm: $(WASM)/immu-sqlite.wasm
	cp wasm/immu-sqlite.mjs wasm/memvfs.mjs $(WASM)/
	@ls -l $(WASM)/immu-sqlite.wasm $(WASM)/immu-sqlite.mjs $(WASM)/memvfs.mjs

# wrapcheck verifies the state and proofs of each report with the C verifier
# and compares the reports: the native C wrapper (W1) and WebAssembly must
# have the same transaction count and the same ledger entries.
wasm-test: wasm $(WRAP)/wrapcheck $(WRAP)/harness-c $(LOADABLE)
	rm -rf $(WASM)/test && mkdir -p $(WASM)/test
	$(NODE) tests/wasm/run.mjs $(WASM)/immu-sqlite.wasm $(LOADABLE) tests/wrappers $(WASM)/test
	$(WRAP)/harness-c register tests/wrappers $(WASM)/test $(WASM)/test/W1.out w1 > $(WASM)/test/W1.log 2>&1
	$(WRAP)/wrapcheck $(WASM)/test/W1.out $(WASM)/test/WWASM.out

# The C suites of `make test`, unchanged, as WebAssembly programs run by Node
# on the real file system (Emscripten's NODERAWFS), with SQLite's own Unix
# VFS. This tests the extension's code as WebAssembly; wasm-test tests the
# shipped module and the host VFS.
WASM_SUITES := ledger sql enable inspect transport adopt proofs
WASM_SUITE_FLAGS := -std=c99 -O1 -DSQLITE_CORE -DIMMU_PORTABLE_SHA256 -Isrc -I$(BUILD) -I$(SQLITE_DIR) \
  -sNODERAWFS=1 -sALLOW_MEMORY_GROWTH -sSTACK_SIZE=$(WASM_STACK) -sEXIT_RUNTIME=1

$(WASM)/sqlite3-node.o: $(SQLITE_DIR)/sqlite3.c
	mkdir -p $(WASM)
	$(EMCC) -O2 $(SQLITE_DEFS) -c $< -o $@

$(WASM)/suite/test_%.js: tests/test_%.c src/immu.c src/immu_inspect.c src/immu_index.c src/immu.h src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h $(BUILD)/vectors.h $(WASM)/sqlite3-node.o
	mkdir -p $(WASM)/suite
	$(EMCC) $(WASM_SUITE_FLAGS) src/immu.c src/immu_verify.c $< $(WASM)/sqlite3-node.o -o $@

$(WASM)/suite/test_hash.js: tests/test_hash.c src/immu_verify.c src/immu_verify.h $(BUILD)/vectors.h
	mkdir -p $(WASM)/suite
	$(EMCC) -std=c99 -O1 -DIMMU_PORTABLE_SHA256 -Isrc -I$(BUILD) -sNODERAWFS=1 -sEXIT_RUNTIME=1 src/immu_verify.c $< -o $@

# test_index.c includes immu.c itself.
$(WASM)/suite/test_index.js: tests/test_index.c src/immu.c src/immu_inspect.c src/immu_index.c src/immu.h src/immu_verify.c src/immu_verify.h src/immu_p256.c src/immu_p256_table.h $(BUILD)/index_vectors.h $(WASM)/sqlite3-node.o
	mkdir -p $(WASM)/suite
	$(EMCC) $(WASM_SUITE_FLAGS) src/immu_verify.c $< $(WASM)/sqlite3-node.o -o $@

wasm-suites: $(WASM)/suite/test_hash.js $(WASM)/suite/test_index.js $(addprefix $(WASM)/suite/test_,$(addsuffix .js,$(WASM_SUITES)))
	$(NODE) $(WASM)/suite/test_hash.js
	rm -rf $(WASM)/suite/run && mkdir -p $(addprefix $(WASM)/suite/run/,$(WASM_SUITES) index)
	$(NODE) $(WASM)/suite/test_index.js $(WASM)/suite/run/index
	for t in ledger sql enable inspect transport adopt; do $(NODE) $(WASM)/suite/test_$$t.js $(WASM)/suite/run/$$t || exit 1; done
	$(NODE) $(WASM)/suite/test_proofs.js $(WASM)/suite/run/proofs $(WASM)/suite/run/proofs/proofs.json
	@echo "wasm-suites: the C suites pass as WebAssembly"
