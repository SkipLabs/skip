SHELL := /bin/bash

SKARGO_PROFILE?=release
SKARGO_JOBS?=4
export SKARGO_JOBS
# Opt-in one-shot compilation (e.g. SKARGO_ONE_SHOT=1 in ephemeral CI builds)
# to avoid creating throwaway state.db / ThinLTO caches; gated on `skargo
# build --help` so older toolchains without --one-shot degrade gracefully.
SKARGO_ONE_SHOT?=
skargo_one_shot=$(if $(filter 1,$(SKARGO_ONE_SHOT)),$$(skargo build --help 2>&1 | grep -q -- --one-shot && echo --one-shot))
NPM_WORKSPACE_DIRS=$(shell jq --raw-output "[.workspaces[] | select((startswith(\"sql\") or contains(\"examples\")) | not)] | .[]" ../package.json)
NPM_WORKSPACES=$(patsubst %,-w %,$(NPM_WORKSPACE_DIRS))
# Use install-all when test-all or install-all is requested so `build` reuses
# install-all instead of running a redundant `npm install $(NPM_WORKSPACES)`.
INSTALL_TARGET?=$(if $(filter test-all install-all,$(MAKECMDGOALS)),install-all,install)
# Pass -jN to internal sub-makes only when the caller did not already supply a
# jobserver (-j), avoiding GNU Make's "resetting jobserver mode" warning.
PARALLEL_J2=$(if $(filter -j% --jobserver-%,$(MAKEFLAGS)),,-j2)
PARALLEL_J3=$(if $(filter -j% --jobserver-%,$(MAKEFLAGS)),,-j3)
PARALLEL_J4=$(if $(filter -j% --jobserver-%,$(MAKEFLAGS)),,-j4)
PARALLEL_J6=$(if $(filter -j% --jobserver-%,$(MAKEFLAGS)),,-j6)

.PHONY: default
default: install

# tell skipruntime-ts/addon build script to link unversioned libskipruntime.so
export SKIPRUNTIME_VERSION=dev
# config linker to find libskipruntime.so
export LDFLAGS=-L$(realpath $(CURDIR)/..)/build/skipruntime/
export LD_LIBRARY_PATH=$(realpath $(CURDIR)/..)/build/skipruntime/

define check_out
	@result=$$(diff $(1) $(2)); \
	code=$$?; \
	if [ $$code -ne 0 ] && [ -e $(2).alt ]; then \
		result=$$(diff $(1) $(2).alt); \
		code=$$?; \
	fi; \
	if [ $$code -ne 0 ]; then \
		echo "$$result"; \
	fi
endef

.PHONY: libskipruntime
# SKIP_NATIVE_BUILDS_IF_PRESENT (set by the CircleCI skipruntime jobs after
# restoring the native-artifacts cache, keyed on these build inputs by
# bin/native_artifacts_cache_key.sh) skips the build when the artifact is
# already there; on a cache miss the build runs unchanged.
libskipruntime:
	@if [ -n "$$SKIP_NATIVE_BUILDS_IF_PRESENT" ] && [ -f ../build/skipruntime/libskipruntime.so ]; then \
	  echo "../build/skipruntime/libskipruntime.so present; skipping build (SKIP_NATIVE_BUILDS_IF_PRESENT)"; \
	else \
	  skargo build $(skargo_one_shot) --jobs $(SKARGO_JOBS) --release --lib --manifest-path=skiplang/ffi/Skargo.toml --out-dir=../build/skipruntime/; \
	fi

.PHONY: libskipruntime-wasm
# Build libskipruntime.wasm into an isolated --target-dir under
# skiplang/ffi/target/wasm so it can run concurrently with the host
# libskipruntime build without racing on host build-scripts or per-unit
# state.db under skiplang/ffi/target/.fingerprints/. Wasm32 builds deliberately
# omit $(skargo_one_shot): the reactive backend compiles Wasm units in parallel
# and preserves Wasm32 hybrid GC.
libskipruntime-wasm:
	@if [ -n "$$SKIP_NATIVE_BUILDS_IF_PRESENT" ] && [ -f wasm/dist/src/libskipruntime.wasm ]; then \
	  echo "wasm/dist/src/libskipruntime.wasm present; skipping build (SKIP_NATIVE_BUILDS_IF_PRESENT)"; \
	else \
	  skargo build --jobs $(SKARGO_JOBS) --release --target wasm32-unknown-unknown --lib --manifest-path=skiplang/ffi/Skargo.toml --target-dir=skiplang/ffi/target/wasm --out-dir=wasm/dist/src/; \
	fi

.PHONY: install
install: libskipruntime
	../bin/cd_sh .. "npm install $(NPM_WORKSPACES)"

.PHONY: install-all
install-all: libskipruntime
	../bin/cd_sh .. "npm install"

# Like install-all but without the native libskipruntime build, for consumers
# that only need the TypeScript sources installed (typecheck/lint/wasm), never
# the native addon. --ignore-scripts skips the addon's node-gyp rebuild, which
# would otherwise fail to link the (unbuilt) libskipruntime.so.
.PHONY: install-all-no-native
install-all-no-native:
	../bin/cd_sh .. "npm install --ignore-scripts"

# check-ts only runs tsc/eslint; neither loads the native addon (it is pulled in
# at runtime via an untyped createRequire that the type-checker never resolves),
# so building libskipruntime here is redundant with the skipruntime/-bun jobs
# that do load it.
.PHONY: check-ts
check-ts: install-all-no-native
	../bin/check-ts.sh

.PHONY: check-tscert
check-tscert: install-all-no-native
	../bin/check-tscert.sh

# Overlap the Wasm skargo build with the host libskipruntime build + npm install
# (including the addon's node-gyp rebuild), then compile TS workspaces with
# SKIP_NATIVE_BUILDS_IF_PRESENT=1 so @skipruntime/wasm reuses the freshly built
# (or cached) libskipruntime.wasm without invoking skargo a second time.
.PHONY: build
build:
	$(MAKE) --no-print-directory $(PARALLEL_J2) $(INSTALL_TARGET) libskipruntime-wasm
	SKIP_NATIVE_BUILDS_IF_PRESENT=1 ../bin/build_ts_workspaces.py $(NPM_WORKSPACE_DIRS)

bunrun-%: build
	bun run examples/$*.ts

bunclient-%:
	bun run examples/$*-client.ts

bunserver-%:
	bun run examples/$*-server.ts

noderun-%: build
	node examples/dist/$*.js

nodeclient-%:
	cd examples && tsc
	node examples/dist/$*-client.js

nodeserver-%:
	cd examples && tsc
	node examples/dist/$*-server.js

.PHONY: clean
clean:
	make -C .. clean

.PHONY: run-test
run-test:
	../bin/cd_sh tests "npm run test"

.PHONY: test
test: build
	$(MAKE) --no-print-directory run-test

.PHONY: run-build-examples
run-build-examples:
	../bin/cd_sh examples "npm run build -w skipruntime-examples"

.PHONY: build-examples
build-examples: build
	$(MAKE) --no-print-directory run-build-examples

test-example-%:
	../bin/cd_sh tests/examples "./$*.sh /tmp/$*.out /tmp/$*.err"
	@echo "diff /tmp/$*.out tests/examples/$*.exp.out"
	$(call check_out,/tmp/$*.out,tests/examples/$*.exp.out)
	diff /tmp/$*.err tests/examples/$*.exp.err

test-wasm-example-%:
	../bin/cd_sh tests/examples "./$*.sh /tmp/$*-wasm.out /tmp/$*-wasm.err"
	@echo "diff /tmp/$*-wasm.out tests/examples/$*.exp.out"
	$(call check_out,/tmp/$*-wasm.out,tests/examples/$*.exp.out)
	diff /tmp/$*-wasm.err tests/examples/$*.exp.err

test-native-example-%:
	../bin/cd_sh tests/examples "./$*.sh /tmp/$*-native.out /tmp/$*-native.err native"
	@echo "diff /tmp/$*-native.out tests/examples/$*.exp.out"
	$(call check_out,/tmp/$*-native.out,tests/examples/$*.exp.out)
	diff /tmp/$*-native.err tests/examples/$*.exp.err

.PHONY: run-bun-unit
run-bun-unit:
	cd tests && \
	bun --bun ../../node_modules/.bin/mocha --config .mocharc.bun.json

.PHONY: test-bun-unit
test-bun-unit: build
	$(MAKE) --no-print-directory run-bun-unit

.PHONY: run-bun-examples
run-bun-examples:
	cd tests/examples/bun && ./run_examples.sh

.PHONY: test-bun-examples
test-bun-examples: build
	$(MAKE) --no-print-directory run-bun-examples

# Unit tests use Postgres (5432) and Kafka (9092); examples use only local
# ports 3587-3591, 8080-8082, 9998-9999 and examples/db.sqlite, so the two
# suites have no shared state and can run concurrently once `build` finishes.
.PHONY: test-skipruntime-ts-bun
test-skipruntime-ts-bun: build
	$(MAKE) --no-print-directory $(PARALLEL_J2) run-bun-unit run-bun-examples

EXAMPLES := $(patsubst tests/examples/%.sh,%,$(wildcard tests/examples/*.sh))

# Examples partition into three disjoint port/resource lanes:
#   Lane 8080 (ports 8080-8082, ./db.sqlite): database -> groups (serialized)
#   Lane 3587 (ports 3587-3591):              departures (3590-3591) & sum (3587-3588)
#                                             in parallel -> remote (3587-3590)
#   Lane 9998 (ports 9998-9999):              sheet
# Any future example not in KNOWN_EXAMPLES runs serially afterwards so it is
# never skipped and never races on an undocumented port.
KNOWN_EXAMPLES := database departures groups remote sheet sum
EXTRA_EXAMPLES := $(filter-out $(KNOWN_EXAMPLES),$(EXAMPLES))

.PHONY: test-wasm-lane-8080 test-wasm-lane-3587 test-wasm-lane-9998
test-wasm-lane-8080:
	$(if $(filter database,$(EXAMPLES)),$(MAKE) --no-print-directory test-wasm-example-database)
	$(if $(filter groups,$(EXAMPLES)),$(MAKE) --no-print-directory test-wasm-example-groups)

test-wasm-lane-3587:
	$(if $(filter departures sum,$(EXAMPLES)),$(MAKE) --no-print-directory $(PARALLEL_J2) $(patsubst %,test-wasm-example-%,$(filter departures sum,$(EXAMPLES))))
	$(if $(filter remote,$(EXAMPLES)),$(MAKE) --no-print-directory test-wasm-example-remote)

test-wasm-lane-9998:
	$(if $(filter sheet,$(EXAMPLES)),$(MAKE) --no-print-directory test-wasm-example-sheet)

.PHONY: test-wasm-examples
test-wasm-examples:
	$(MAKE) --no-print-directory $(PARALLEL_J4) test-wasm-lane-8080 test-wasm-lane-3587 test-wasm-lane-9998
	$(if $(EXTRA_EXAMPLES),$(MAKE) --no-print-directory $(patsubst %,test-wasm-example-%,$(EXTRA_EXAMPLES)))

.PHONY: test-native-lane-8080 test-native-lane-3587 test-native-lane-9998
test-native-lane-8080:
	$(if $(filter database,$(EXAMPLES)),$(MAKE) --no-print-directory test-native-example-database)
	$(if $(filter groups,$(EXAMPLES)),$(MAKE) --no-print-directory test-native-example-groups)

test-native-lane-3587:
	$(if $(filter departures sum,$(EXAMPLES)),$(MAKE) --no-print-directory $(PARALLEL_J2) $(patsubst %,test-native-example-%,$(filter departures sum,$(EXAMPLES))))
	$(if $(filter remote,$(EXAMPLES)),$(MAKE) --no-print-directory test-native-example-remote)

test-native-lane-9998:
	$(if $(filter sheet,$(EXAMPLES)),$(MAKE) --no-print-directory test-native-example-sheet)

.PHONY: test-native-examples
test-native-examples:
	$(MAKE) --no-print-directory $(PARALLEL_J4) test-native-lane-8080 test-native-lane-3587 test-native-lane-9998
	$(if $(EXTRA_EXAMPLES),$(MAKE) --no-print-directory $(patsubst %,test-native-example-%,$(EXTRA_EXAMPLES)))

.PHONY: test-error-types
test-error-types: # Best-effort check that we don't throw generic JS errors; prefer some version of SkipError instead.
	grep -qr "throw new Error" $(CURDIR) \
	--exclude-dir node_modules \
	--exclude-dir dist \
	--exclude-dir native \
	--exclude-dir examples \
	--exclude-dir tests

.PHONY: run-all-examples
run-all-examples:
	$(MAKE) --no-print-directory run-build-examples
	$(MAKE) --no-print-directory test-wasm-examples
	$(MAKE) --no-print-directory test-native-examples

# After `build`, run Mocha unit tests (Postgres 5432 / Kafka 9092), the
# error-type check, and the example build + Wasm/Native example suites (local
# ports 3587-3591, 8080-8082, 9998-9999 and examples/db.sqlite) concurrently.
# The three lanes share no files, ports, or services (same isolation as
# `test-skipruntime-ts-bun`); `-j6` leaves enough jobserver slots for the
# parallel example port lanes inside `run-all-examples`.
.PHONY: test-all
test-all: build
	$(MAKE) --no-print-directory $(PARALLEL_J6) run-test test-error-types run-all-examples

regen-%:
	cd tests/examples && ./$*.sh ../tests/examples/$*.exp.out ../tests/examples/$*.exp.err

REGEN_TARGETS := $(patsubst %,regen-%,$(EXAMPLES))
.PHONY: regenerate-expectations
regenerate-expectations: build-examples $(REGEN_TARGETS)
