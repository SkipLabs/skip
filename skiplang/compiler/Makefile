OLEVEL   ?= -O3
CXXFLAGS ?= $(OLEVEL)
SKARGO_PROFILE ?= release
SKC_ARGS ?= --canonize-paths
SKARGO_ARGS ?= --profile $(SKARGO_PROFILE) $(foreach opt,$(SKC_ARGS),--skcopt $(opt))
# Older legacy-backend bootstraps use `--split-support-module` when
# `bootstrap/skc_vtables64.ll.gz` is present; guard on `--help` so stages
# built without the legacy backend do not receive the removed flag.
skc_split_support = $(if $(wildcard bootstrap/skc_vtables64.ll.gz),$$(stage$(1)/bin/skc --help 2>&1 | grep -q -- --split-support-module && echo --skcopt --split-support-module))
# Parallel skargo unit compilation. The pinned stage0 bootstrap skargo
# supports --jobs, so the stage1 skargo invocations parallelize their units
# too. skargo never lets a heavy unit (>=100 sources, e.g. the compiler
# self-build, which peaks near the CI job's memory guard) share a slot with
# another unit.
SKARGO_JOBS ?= 4
# The stage builds are never reused incrementally, so they compile one-shot
# once both skargo and skc support `--one-shot` (disposable SKStore.Context on
# the reactive GC backend). Older pre-`--one-shot` skc bootstraps omit it.
SKARGO_ONE_SHOT ?= 1
skargo_one_shot = $(if $(filter 1,$(SKARGO_ONE_SHOT)),$$(stage$(1)/bin/skargo build --help 2>&1 | grep -q -- --one-shot && stage$(1)/bin/skc --help 2>&1 | grep -q -- --one-shot && echo --one-shot))
# Parallel native LLVM codegen shards for one-shot stage builds. Only a skc
# that knows `--codegen-units` gets it, preserving stage0 bootstrap
# compatibility across bumps. Set `SKC_CODEGEN_UNITS=1` to force monolithic IR.
SKC_CODEGEN_UNITS ?= 8
skc_codegen_units = $$(stage$(1)/bin/skc --help 2>&1 | grep -q -- --codegen-units && echo --skcopt --codegen-units=$(SKC_CODEGEN_UNITS))
# Skip linking (and per-unit clang++ object compilation when skc supports
# `--emit=llvm-ir-units`) for IR-only bootstrap promotion and fixpoint builds.
# Guarded on `skargo build --help` so older bootstraps ignore it cleanly.
SKARGO_NO_LINK ?= 0
skargo_no_link = $(if $(filter 1,$(SKARGO_NO_LINK)),$$(stage$(1)/bin/skargo build --help 2>&1 | grep -q -- --no-link && echo --no-link))
# Skip cross-unit ThinLTO link-time re-optimization for disposable bootstrap
# verification builds (ThinLTO only affects clang++/lld and never `.ll` IR).
SKC_NO_THINLTO ?= 0
skc_no_thinlto = $(if $(filter 1,$(SKC_NO_THINLTO)),$$(stage$(1)/bin/skc --help 2>&1 | grep -q -- --thinlto && echo --skcopt --no-thinlto))
STAGE    ?= 1
# Set STAGE_DEPS=0 when the previous stage is already present (e.g. restored
# from a CI artifact or just built in the same script) so `make stage2/bin/skc`
# does not recurse into the phony `stage1` aggregate.
STAGE_DEPS ?= 1
stage_dep = $(if $(filter 1,$(STAGE_DEPS)),stage$(1))

# Parallel by default: stage0's links and prelude build are independent, and
# the stageN skargo invocations are ordered by prerequisites so that no two
# ever share a target dir concurrently (they would race on the per-unit
# state.db files, #1581); the prelude Makefile also flocks its in-source-tree
# compiles. Default to -j unless the caller already passed one; JOBS=1 forces
# the old fully serial build. Only the top-level make adds -j: sub-makes
# inherit it through the jobserver.
JOBS ?= $(shell n=$$(nproc 2>/dev/null || echo 4); echo $$(( n > 16 ? 16 : n )))
ifeq ($(MAKELEVEL),0)
ifeq ($(findstring j,$(MAKEFLAGS)),)
MAKEFLAGS += -j$(JOBS)
endif
endif

prefix   ?= /usr/local
exec_prefix ?= $(prefix)
bindir   ?= $(exec_prefix)/bin
libdir   ?= $(exec_prefix)/lib


.PHONY: default
default: stage$(STAGE)

# Each stage target names a *directory*, so as a file target with no
# prerequisites make considers it up to date the moment the directory exists:
# once you had built a stage, `make stageN` printed "'stageN' is up to date" and
# recursed into nothing, leaving however stale a skc was already sitting there.
# That is how a stage0 built weeks earlier survived a `git pull`, a bootstrap
# submodule bump and a rebuild: nothing ever asked make to look inside the
# directory again. They are aggregates, so make them phony and always recurse;
# the rules they recurse into key off real inputs (stage0) or delegate freshness
# to skargo (stage1+), so an up-to-date tree still does nothing.
#
# The stages have to be listed explicitly rather than matched with `stage%`:
# make skips implicit-rule search for phony targets, so a phony target built by
# a pattern rule gets "Nothing to be done" instead. Naming them also turns a
# typo like `make stage7` into an error rather than a successful no-op. Nothing
# in the tree uses a stage name outside 0-3 and D (Docker/CI use STAGE=0/1,
# bin/bump_bootstrap.sh uses stage3 and promote).
.PHONY: stage0 stage1 stage2 stage3 stageD
stage0 stage1 stage2 stage3 stageD:
	mkdir -p $@
	$(MAKE) $@/bin/skc $@/bin/skfmt $@/bin/skargo $@/lib/libstd.sklib

.PRECIOUS: build/%.ll build/%.o
build/%.ll: bootstrap/%.ll.gz | check-bootstrap
	mkdir -p $(@D)
	gunzip -c $< > $@

# Compile each unpacked bootstrap LLVM IR module to a separate object file so
# `skc_out64.o`, `skc_vtables64.o`, `skargo_*.o`, and `skfmt_*.o` compile in
# parallel under `make -j` (and `skargo`/`skfmt` overlap `skc_out64.o` instead
# of waiting for `stage0/lib/libstd.sklib`).
# `-trap-unreachable` ensures functions whose body folds to `entry: unreachable`
# (e.g. specialized on `_`) emit a `ud2`/`brk` instead of 0 bytes, avoiding
# 0-length `.eh_frame` FDEs that collide with the next function in LLD's
# `.eh_frame_hdr` and trigger `std::terminate()` during unwinding.
build/%.o: build/%.ll
	clang++ $(STAGE0_CFLAGS) -mllvm -trap-unreachable -mllvm -no-trap-after-noreturn $(CXXFLAGS) -c -o $@ $<

# The compiler is bootstrapped from the pre-compiled IR shipped in the
# `bootstrap` submodule. If that submodule is not at the commit recorded in this
# checkout, skc gets built from mismatched IR and typically crashes at runtime
# with an opaque internal error (e.g. "Invariant violation"). Fail early with a
# clear remedy instead. (No-op outside a git checkout, e.g. source tarballs.)
.PHONY: check-bootstrap
check-bootstrap:
	@if git submodule status bootstrap 2>/dev/null | grep -qE '^[-+U]'; then \
	  echo "" >&2; \
	  echo "ERROR: the bootstrap submodule (skiplang/compiler/bootstrap) is out of sync with" >&2; \
	  echo "the commit recorded in this checkout, so skc would be built from mismatched IR." >&2; \
	  echo "Sync it before building:" >&2; \
	  echo "" >&2; \
	  echo "    git submodule update --init skiplang/compiler/bootstrap" >&2; \
	  echo "" >&2; \
	  exit 1; \
	fi

# Grouped (&:) so the recipe runs once under -j, not once per target.
# Real prerequisites (not .PHONY) so an unchanged prelude does not re-copy the
# archives and force the stage0 links below to re-run on every invocation.
PRELUDE_BUILD_SRCS=../prelude/Makefile ../prelude/runtime/Makefile \
	$(filter-out ../prelude/runtime/magic.c,$(wildcard ../prelude/runtime/*.c)) \
	$(wildcard ../prelude/runtime/*.h) $(wildcard ../prelude/runtime/*.cpp) \
	$(wildcard ../prelude/libbacktrace/*.c) $(wildcard ../prelude/libbacktrace/*.h) \
	../prelude/libbacktrace/configure
build/libskip_runtime64.a build/libbacktrace.a &: $(PRELUDE_BUILD_SRCS)
	OUT_DIR=$$(realpath ./build) $(MAKE) -C ../prelude
	# prelude/build.sk reuses a Makefile-built libbacktrace from
	# ./build/libbacktrace.a (relative to the prelude package) instead of
	# running configure+make itself; stage the fresh archive there so the
	# skargo-driven prelude builds skip their own libbacktrace build. Keep
	# this a side effect of this rule, not a prerequisite of the stageN
	# rules: the stage aggregates recurse through sub-makes, and a prereq
	# here would make several make levels run this recipe concurrently.
	mkdir -p ../prelude/build
	cp build/libbacktrace.a ../prelude/build/libbacktrace.a

# Not .PHONY: the rule has real prerequisites and produces the file, so an
# unchanged stage0 is not rebuilt on every invocation. The prelude sources
# are prerequisites so a prelude edit re-runs the sub-make (which rebuilds
# libstd.sklib via its own rules).
# Needs stage0/bin/skc on PATH (built from the pinned bootstrap IR); under -j
# the link must finish before the prelude sub-make looks for skc.
# LIB_DIR points at the archive built for the stage0 links, so the prelude
# Makefile copies it instead of running libbacktrace's configure again.
stage0/lib/libstd.sklib: stage0/bin/skc $(shell [ -d ../prelude/src ] && find ../prelude/src -name '*.sk') ../prelude/preamble/preamble64.ll ../prelude/Makefile
	mkdir -p $(@D)
	PATH=$$(realpath stage0/bin):$(PATH) OUT_DIR=$$(realpath stage0/lib) LIB_DIR=$$(realpath build) $(MAKE) -C ../prelude bootstrap

# Persistent files are keyed on the executable's GNU build-id on ELF. Mach-O
# executables always carry an LC_UUID instead, and ld64 rejects --build-id.
# On macOS, link with lld: ld64 rejects the non-object members of .sklib
# archives.
ifeq ($(shell uname -s),Darwin)
STAGE0_CFLAGS ?=
STAGE0_LDFLAGS ?= -fuse-ld=lld
else
STAGE0_CFLAGS ?= -fno-pie
STAGE0_LDFLAGS ?= -no-pie -fuse-ld=lld -Wl,--build-id
endif

bootstrap_vtable = $(patsubst bootstrap/%.gz,build/%,$(wildcard bootstrap/$(1)_vtables64.ll.gz))
bootstrap_vtable_obj = $(patsubst %.ll,%.o,$(call bootstrap_vtable,$(1)))
bootstrap_cgu_objs = $(patsubst bootstrap/%.ll.gz,build/%.o,$(sort $(wildcard bootstrap/$(1)_cgu_*.ll.gz)))
bootstrap_objs = build/$(1)_out64.o $(call bootstrap_cgu_objs,$(1)) $(call bootstrap_vtable_obj,$(1))

STAGE0_OBJS = $(call bootstrap_objs,skc) \
	$(call bootstrap_objs,skargo) \
	$(call bootstrap_objs,skfmt)

# Precompile the bootstrap LLVM IR modules into object files without requiring
# prelude sources, so Docker builds can cache this ~2 min LLVM step across
# prelude edits and share the OS-independent .o files across Debian and Ubuntu.
.PHONY: stage0-objs
stage0-objs: $(STAGE0_OBJS)

stage0/bin/skc: $(call bootstrap_objs,skc) build/libskip_runtime64.a build/libbacktrace.a
	mkdir -p $(@D)
	clang++ $(STAGE0_LDFLAGS) -o $@ $^ -lpthread

stage0/bin/skargo: $(call bootstrap_objs,skargo) stage0/lib/libstd.sklib
	mkdir -p $(@D)
	clang++ $(STAGE0_LDFLAGS) -o $@ $^ -lpthread
ifeq ($(shell uname -s),Darwin)
# The bootstrap skargo crashes when nproc is missing, as on macOS.
	printf '#!/bin/sh\nexec sysctl -n hw.ncpu\n' > $(@D)/nproc
	chmod +x $(@D)/nproc
endif

stage0/bin/skfmt: $(call bootstrap_objs,skfmt) stage0/lib/libstd.sklib
	mkdir -p $(@D)
	clang++ $(STAGE0_LDFLAGS) -o $@ $^ -lpthread

# `stageN/bin/skc` and `stageN/lib/libstd.sklib` are serialized in
# `stageN/target` so they never race on `state.db` (#1581): `libstd.sklib`
# hits `Fresh` on `std [lib]` (#1985) and exports in <0.2s. `stageN/bin/skfmt`
# and `stageN/bin/skargo` each get their own target dir (`stageN/target-skfmt`,
# `stageN/target-skargo`) so both build concurrently with `skc` under `-j`
# (finishing in ~35-50s, well before `skc` peaks near CI's 14 GiB RSS guard),
# removing ~24s of serial `skfmt` tail from the `make STAGE=1` critical path.
stage1/bin/skc: $(call stage_dep,0)
	PATH=$$(realpath stage0/bin):$(PATH) skargo build $(SKARGO_ARGS) $(call skc_split_support,0) $(call skc_codegen_units,0) $(call skc_no_thinlto,0) $(call skargo_one_shot,0) $(call skargo_no_link,0) --jobs $(SKARGO_JOBS) --bin skc --out-dir stage1/bin --target-dir stage1/target
stage1/lib/libstd.sklib: $(call stage_dep,0) stage1/bin/skc
	PATH=$$(realpath stage0/bin):$(PATH) skargo build $(SKARGO_ARGS) $(call skc_split_support,0) $(call skc_codegen_units,0) $(call skc_no_thinlto,0) $(call skargo_one_shot,0) --jobs $(SKARGO_JOBS) --lib --out-dir stage1/lib --target-dir stage1/target --manifest-path ../prelude/Skargo.toml
stage1/bin/skfmt: $(call stage_dep,0)
	PATH=$$(realpath stage0/bin):$(PATH) skargo build $(SKARGO_ARGS) $(call skc_split_support,0) $(call skc_codegen_units,0) $(call skc_no_thinlto,0) $(call skargo_one_shot,0) $(call skargo_no_link,0) --jobs $(SKARGO_JOBS) --bin skfmt --out-dir stage1/bin --target-dir stage1/target-skfmt
stage1/bin/skargo: $(call stage_dep,0)
	PATH=$$(realpath stage0/bin):$(PATH) skargo build $(SKARGO_ARGS) $(call skc_split_support,0) $(call skc_codegen_units,0) $(call skc_no_thinlto,0) $(call skargo_one_shot,0) $(call skargo_no_link,0) --jobs $(SKARGO_JOBS) --bins --out-dir stage1/bin --target-dir stage1/target-skargo --manifest-path ../skargo/Skargo.toml

# Stage 2 and stage 3 build `skc`, `skfmt`, and `skargo` as separate targets
# with isolated target dirs (`target`, `target-skfmt`, `target-skargo`) so
# `make stage2` / `make stage3` build all four outputs concurrently without
# `state.db` races (#1581), while fixpoint checks (`bin/bump_bootstrap.sh`) can
# build only `stageN/bin/skc`.
stage2/bin/skc: $(call stage_dep,1)
	PATH=$$(realpath stage1/bin):$(PATH) skargo build $(SKARGO_ARGS) $(call skc_split_support,1) $(call skc_codegen_units,1) $(call skc_no_thinlto,1) $(call skargo_one_shot,1) $(call skargo_no_link,1) --jobs $(SKARGO_JOBS) --bin skc --out-dir stage2/bin --target-dir stage2/target
stage2/lib/libstd.sklib: $(call stage_dep,1) stage2/bin/skc
	PATH=$$(realpath stage1/bin):$(PATH) skargo build $(SKARGO_ARGS) $(call skc_split_support,1) $(call skc_codegen_units,1) $(call skc_no_thinlto,1) $(call skargo_one_shot,1) --jobs $(SKARGO_JOBS) --lib --out-dir stage2/lib --target-dir stage2/target --manifest-path ../prelude/Skargo.toml
stage2/bin/skfmt: $(call stage_dep,1)
	PATH=$$(realpath stage1/bin):$(PATH) skargo build $(SKARGO_ARGS) $(call skc_split_support,1) $(call skc_codegen_units,1) $(call skc_no_thinlto,1) $(call skargo_one_shot,1) $(call skargo_no_link,1) --jobs $(SKARGO_JOBS) --bin skfmt --out-dir stage2/bin --target-dir stage2/target-skfmt
stage2/bin/skargo: $(call stage_dep,1)
	PATH=$$(realpath stage1/bin):$(PATH) skargo build $(SKARGO_ARGS) $(call skc_split_support,1) $(call skc_codegen_units,1) $(call skc_no_thinlto,1) $(call skargo_one_shot,1) $(call skargo_no_link,1) --jobs $(SKARGO_JOBS) --bins --out-dir stage2/bin --target-dir stage2/target-skargo --manifest-path ../skargo/Skargo.toml

# skargo writes the self-hosted IR to stageN/target/host/$(SKARGO_PROFILE)/deps/skc-*.ll,
# not to stageN/bin/skc.ll, so the old `-diff stage2/bin/skc.ll stage3/bin/skc.ll` silently
# no-op'd on missing files (#1498). Compare the real artifacts instead, report-only as
# before: a byte difference has not been shown to imply a miscompile, and
# bin/bump_bootstrap.sh performs the same check.
stage3/bin/skc: $(call stage_dep,2)
	PATH=$$(realpath stage2/bin):$(PATH) skargo build $(SKARGO_ARGS) $(call skc_split_support,2) $(call skc_codegen_units,2) $(call skc_no_thinlto,2) $(call skargo_one_shot,2) $(call skargo_no_link,2) --jobs $(SKARGO_JOBS) --bin skc --out-dir stage3/bin --target-dir stage3/target
	-@s2=$$(ls stage2/target/host/$(SKARGO_PROFILE)/deps/skc-*.ll 2>/dev/null | grep -v '\.vtables\.ll'); \
	 s3=$$(ls stage3/target/host/$(SKARGO_PROFILE)/deps/skc-*.ll 2>/dev/null | grep -v '\.vtables\.ll'); \
	 d2=$$(ls -d stage2/target/host/$(SKARGO_PROFILE)/deps/skc-*.objs 2>/dev/null); \
	 d3=$$(ls -d stage3/target/host/$(SKARGO_PROFILE)/deps/skc-*.objs 2>/dev/null); \
	 if [ "$$(printf '%s\n' "$$s2" | grep -c .)" -eq 1 ] && [ "$$(printf '%s\n' "$$s3" | grep -c .)" -eq 1 ] && diff -q $$s2 $$s3 > /dev/null; then \
	   echo "Fixpoint OK: stage2 and stage3 skc IR are identical"; \
	 elif [ "$$(printf '%s\n' "$$d2" | grep -c .)" -eq 1 ] && [ "$$(printf '%s\n' "$$d3" | grep -c .)" -eq 1 ] && \
	      [ "$$(ls "$$d2"/*.ll 2>/dev/null | wc -l)" -gt 0 ] && \
	      diff -rq --exclude='*.o' --exclude='*.stamp' --exclude='thinlto-cache' "$$d2" "$$d3" > /dev/null; then \
	   echo "Fixpoint OK: stage2 and stage3 skc unit IR are identical"; \
	 else \
	   echo "Fixpoint NOTE: stage2/stage3 skc IR not confirmed identical (IR globs did not match one artifact each side, or they differ); the test suite is the gate" >&2; \
	 fi
stage3/lib/libstd.sklib: $(call stage_dep,2) stage3/bin/skc
	PATH=$$(realpath stage2/bin):$(PATH) skargo build $(SKARGO_ARGS) $(call skc_split_support,2) $(call skc_codegen_units,2) $(call skc_no_thinlto,2) $(call skargo_one_shot,2) --jobs $(SKARGO_JOBS) --lib --out-dir stage3/lib --target-dir stage3/target --manifest-path ../prelude/Skargo.toml
stage3/bin/skfmt: $(call stage_dep,2)
	PATH=$$(realpath stage2/bin):$(PATH) skargo build $(SKARGO_ARGS) $(call skc_split_support,2) $(call skc_codegen_units,2) $(call skc_no_thinlto,2) $(call skargo_one_shot,2) $(call skargo_no_link,2) --jobs $(SKARGO_JOBS) --bin skfmt --out-dir stage3/bin --target-dir stage3/target-skfmt
stage3/bin/skargo: $(call stage_dep,2)
	PATH=$$(realpath stage2/bin):$(PATH) skargo build $(SKARGO_ARGS) $(call skc_split_support,2) $(call skc_codegen_units,2) $(call skc_no_thinlto,2) $(call skargo_one_shot,2) $(call skargo_no_link,2) --jobs $(SKARGO_JOBS) --bins --out-dir stage3/bin --target-dir stage3/target-skargo --manifest-path ../skargo/Skargo.toml

# stageD is a "direct" build mode, where skc is built from current compiler
# and runtime sources using the skc found in PATH, without using skargo or
# build scripts written in skip; libstd.sklib is built with that stageD
# compiler; skargo and skfmt are built using the skargo found in PATH and the
# stageD compiler

STAGED_SRC = $(shell find ../prelude/src ../arparser/src ../cli/src ../toml/src ../filin/src src -name '*.sk' 2>/dev/null)

stageD/bin/skc: $(STAGED_SRC) $(PRELUDE_BUILD_SRCS)
	mkdir -p $(@D)
	OUT_DIR=$$(realpath stageD/lib) $(MAKE) -C ../prelude default
	SKC_PREAMBLE=../prelude/preamble/preamble64.ll SKARGO_PKG_NAME=skc SKARGO_PKG_VERSION=stageD GIT_COMMIT_HASH=$(shell git rev-parse --short HEAD) SKC_SRC_HASH=$(shell sh tools/compiler_inputs.sh --hash) skc $(SKC_ARGS) --link-args -lpthread --no-std --export-function-as main=skip_main -o stageD/bin/skc $(OLEVEL) stageD/lib/libskip_runtime64.a stageD/lib/libbacktrace.a $(STAGED_SRC)
	mkdir -p stageD/target/host/$(SKARGO_PROFILE)/deps/
	if [ -f stageD/bin/skc.ll ]; then \
	  mv stageD/bin/skc.ll stageD/target/host/$(SKARGO_PROFILE)/deps/skc-d.ll; \
	elif [ -d stageD/bin/skc.objs ]; then \
	  llvm-link -S stageD/bin/skc.objs/*.ll -o stageD/target/host/$(SKARGO_PROFILE)/deps/skc-d.ll; \
	else \
	  echo "ERROR: neither stageD/bin/skc.ll nor stageD/bin/skc.objs produced" >&2; exit 1; \
	fi

stageD/lib/libstd.sklib: stageD/bin/skc
	mkdir -p $(@D)
	PATH=$$(realpath stageD/bin):$(PATH) OUT_DIR=$$(realpath stageD/lib) $(MAKE) -C ../prelude bootstrap

stageD/bin/skargo: stageD/bin/skc stageD/lib/libstd.sklib
	PATH=$$(realpath stageD/bin):$(PATH) skargo build $(SKARGO_ARGS) --jobs $(SKARGO_JOBS) --bin skargo --out-dir stageD/bin --target-dir stageD/target --manifest-path ../skargo/Skargo.toml

# skfmt gets its own target dir so it can build in parallel with skargo under
# -j (they would otherwise share stageD/target, #1581).
stageD/bin/skfmt: stageD/bin/skc stageD/lib/libstd.sklib
	PATH=$$(realpath stageD/bin):$(PATH) skargo build $(SKARGO_ARGS) --jobs $(SKARGO_JOBS) --bin skfmt --out-dir stageD/bin --target-dir stageD/target-skfmt

PROMOTE_BINS ?= skc skargo skfmt

.PHONY: promote
promote: $(call stage_dep,$(STAGE))
	@set -eu; \
	base_ncgus=$${BOOTSTRAP_CGUS:-8}; \
	case "$$base_ncgus" in \
	  ''|*[!0-9]*) echo "ERROR: BOOTSTRAP_CGUS must be a positive integer (got '$$base_ncgus')" >&2; exit 1 ;; \
	esac; \
	if [ "$$base_ncgus" -lt 1 ]; then echo "ERROR: BOOTSTRAP_CGUS must be a positive integer (got '$$base_ncgus')" >&2; exit 1; fi; \
	pids=; \
	trap 'if [ -n "$$pids" ]; then kill $$pids 2>/dev/null || true; wait $$pids 2>/dev/null || true; fi; exit 130' INT TERM HUP; \
	for name in $(PROMOTE_BINS); do \
	  ( \
	    set -eu; \
	    target_dir=target; \
	    if [ "$$name" = skargo ] && [ -d "stage$(STAGE)/target-skargo" ]; then target_dir=target-skargo; fi; \
	    if [ "$$name" = skfmt ] && [ -d "stage$(STAGE)/target-skfmt" ]; then target_dir=target-skfmt; fi; \
	    deps="stage$(STAGE)/$$target_dir/host/$(SKARGO_PROFILE)/deps"; \
	    main=; for file in "$$deps"/$$name-*.ll; do \
	      case "$$file" in *.vtables.ll) continue;; esac; \
	      test -f "$$file" || continue; \
	      test -z "$$main"; main=$$file; \
	    done; \
	    if [ -n "$$main" ]; then \
	      cp "$$main" "bootstrap/$${name}_out64.ll"; \
	      gzip --best --force --no-name "bootstrap/$${name}_out64.ll"; \
	      rm -f "bootstrap/$${name}_cgu_"*.ll.gz; \
	      table=$${main%.ll}.vtables.ll; \
	      if test -f "$$table"; then \
	        cp "$$table" "bootstrap/$${name}_vtables64.ll"; \
	        gzip --best --force --no-name "bootstrap/$${name}_vtables64.ll"; \
	      else \
	        rm -f "bootstrap/$${name}_vtables64.ll.gz"; \
	      fi; \
	    else \
	      objs=; for dir in "$$deps"/$$name-*.objs; do \
	        test -d "$$dir" || continue; \
	        test -z "$$objs"; objs=$$dir; \
	      done; \
	      test -n "$$objs"; \
	      if test -f "$$objs/vtables.ll" && test -f "$$objs/cgu_0.ll"; then \
	        llvm-link -S "$$objs"/cgu_*.ll -o "bootstrap/$${name}_out64.ll"; \
	        gzip --best --force --no-name "bootstrap/$${name}_out64.ll"; \
	        cp "$$objs/vtables.ll" "bootstrap/$${name}_vtables64.ll"; \
	        gzip --best --force --no-name "bootstrap/$${name}_vtables64.ll"; \
	        rm -f "bootstrap/$${name}_cgu_"*.ll.gz; \
	      else \
	        ncgus="$$base_ncgus"; \
	        if [ "$$name" != skc ] && [ "$$ncgus" -gt 4 ]; then ncgus=4; fi; \
	        exec python3 tools/promote_cgus.py --out-dir bootstrap --parallel-bins $(words $(PROMOTE_BINS)) "$$objs" "$$name" "$$ncgus"; \
	      fi; \
	    fi; \
	  ) & \
	  pids="$$pids $$!"; \
	done; \
	status=0; for pid in $$pids; do wait "$$pid" || status=1; done; exit "$$status"
	@echo "Push to bootstrap repository: cd $$(realpath ./bootstrap); git add -A -- ':!.promote-*'; git commit -m 'Update to $(shell git describe --always)'; git push; cd -"

.PHONY: install
install: stage$(STAGE)
	install -d $(libdir)
	install -m 644 stage$(STAGE)/lib/libstd.sklib $(libdir)
	install -d $(bindir)
	install -m 755 stage$(STAGE)/bin/skc stage$(STAGE)/bin/skfmt stage$(STAGE)/bin/skargo $(bindir)

.PHONY: clean clean-stages
clean:
	OUT_DIR=$$(realpath ./build) $(MAKE) -C ../prelude clean
	rm -Rf stage* build

# Remove stage directories and unpacked/compiled bootstrap objects while keeping
# the compiled prelude C runtime and libbacktrace archives in build/ (and
# ../prelude/build/) so a rebuild from freshly promoted bootstrap/*.ll.gz
# does not re-run libbacktrace's configure+make.
clean-stages:
	rm -Rf stage* build/*.ll build/*.o

.PHONY: test
test: stage$(STAGE)
	PATH=$$(realpath stage$(STAGE)/bin):$(PATH) skargo test
