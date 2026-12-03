# Debugger tests of the new backend's DWARF (see src/reactive/DWARF.md).
#
# Each PROGRAM.sk.in that has a PROGRAM.gdb (resp. PROGRAM.lldb) command file
# is compiled with `skc` (reactive backend, default) at every level of LEVELS, run under the
# debugger in batch mode, and the filtered output is compared with
# PROGRAM-LEVEL.gdb.expected (resp. .lldb.expected). Expectations are per
# debugger and per level: at -O2 a value may be "optimized out", it must never
# be wrong, and the debugger must never crash.
#
#   make gdb            run gdb, compare with the expectations
#   make gdb-show       run gdb, print the filtered output
#   make gdb-accept     record the current gdb output as the expectation
#   make lldb, lldb-show, lldb-accept   same with lldb
#   make clean
#
# Variables: SKC_DIR (skc and deps/), OUT (scratch), GDB, LLDB, LEVELS.

HERE    := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
SKC_DIR ?= $(abspath $(HERE)/../../../target/host/release)
OUT     ?= /tmp/skc-codegen-debug
GDB     ?= gdb
LLDB    ?= lldb-20
LEVELS  ?= O0 O2
# lldb sometimes hangs at `run` in containers, even on plain C programs.
LLDB_TRIES ?= 3

GDB_PROGRAMS  := $(patsubst $(HERE)/%.gdb,%,$(wildcard $(HERE)/*.gdb))
LLDB_PROGRAMS := $(patsubst $(HERE)/%.lldb,%,$(wildcard $(HERE)/*.lldb))
GDB_RUNS  := $(foreach p,$(GDB_PROGRAMS),$(foreach l,$(LEVELS),$(p)-$(l)))
LLDB_RUNS := $(foreach p,$(LLDB_PROGRAMS),$(foreach l,$(LEVELS),$(p)-$(l)))

# Program name and level of a run name such as debug_params-O2.
program = $(patsubst %-$(lastword $(subst -, ,$(1))),%,$(1))
level   = $(lastword $(subst -, ,$(1)))

# Keeps what the debugger shows about values and frames, without addresses,
# and any sign of a debugger crash.
NORMALIZE := sed -E 's/0x[0-9a-f]+/0xADDR/g; s/<sk\.str\.[0-9a-f]+\+[0-9]+> //g; s|$(OUT)/||g'
GDB_KEEP  := grep -aE '^(\$$[0-9]+ = |Breakpoint 1, |\#[0-9]+ |[a-z_][a-z0-9_]* = )|internal|Fatal|Recursive|error|optimized out'
LLDB_KEEP := grep -aE '^\(|^ *(\* )?frame \#|internal|crash|error|unhandled|optimized out' | grep -av '^\(lldb\)'

.PHONY: all gdb gdb-show gdb-accept lldb lldb-show lldb-accept clean
.SECONDARY:
.SECONDEXPANSION:

all: gdb lldb

$(OUT):
	mkdir -p $@

# The source keeps the program's name, so the line table names it.
$(OUT)/%.sk: $(HERE)/%.sk.in | $(OUT)
	cp $< $@

# One binary per level, named after it (a binary silently overwritten by
# another level once led to a wrong conclusion, see DWARF.md section 9).
define BIN_RULE
$(OUT)/%-$(1).bin: $(OUT)/%.sk $(SKC_DIR)/skc
	cd $(OUT) && env -u LD_LIBRARY_PATH $(SKC_DIR)/skc \
	  --sysroot $(SKC_DIR)/deps -g \
	  --export-function-as main=skip_main -$(1) -o $$@ $$*.sk \
	  > $$@.log 2>&1 || { cat $$@.log; exit 1; }
endef
$(foreach l,$(LEVELS),$(eval $(call BIN_RULE,$(l))))

# gdb-batch.sh runs each command as its own -ex, so one failing command
# (a value optimized away at -O2) does not hide the following ones.
$(OUT)/%.gdb.out: $(OUT)/%.bin $(HERE)/$$(call program,$$*).gdb $(HERE)/gdb-batch.sh
	env -u LD_LIBRARY_PATH timeout 60 $(HERE)/gdb-batch.sh $(GDB) \
	  $(HERE)/$(call program,$*).gdb $< 2>&1 \
	  | $(GDB_KEEP) | $(NORMALIZE) > $@ || true

$(OUT)/%.lldb.out: $(OUT)/%.bin $(HERE)/$$(call program,$$*).lldb
	for i in $$(seq $(LLDB_TRIES)); do \
	  env -u LD_LIBRARY_PATH timeout 60 $(LLDB) -b \
	    -s $(HERE)/$(call program,$*).lldb $< > $@.raw 2>&1; \
	  grep -q 'stop reason' $@.raw && break; \
	done; \
	$(LLDB_KEEP) < $@.raw | $(NORMALIZE) > $@ || true

# Compare every run with its expectation; report all failures. Before
# that, the output is checked against PROGRAM.must, one extended regexp per
# line: it must match a line of the output, or, prefixed with "! ", match
# none; "O0: " restricts a line to one level. A wrong value then fails even
# if it was recorded by an accept.
define CHECK
	@fail=0; \
	for r in $(2); do \
	  exp=$(HERE)/$$r.$(1).expected; out=$(OUT)/$$r.$(1).out; \
	  must=$(HERE)/$$(echo $$r | sed 's/-O[0-9s]*$$//').must; \
	  if [ -f $$must ]; then \
	    lvl=$$(echo $$r | sed 's/.*-\(O[0-9s]*\)$$/\1/'); \
	    while IFS= read -r re; do \
	      case "$$re" in ''|\#*) continue;; esac; \
	      case "$$re" in O[0-9s]*:\ *) \
	        [ "$${re%%:*}" = "$$lvl" ] || continue; re=$${re#*: };; esac; \
	      case "$$re" in \
	      !\ *) re=$${re#! }; \
	        ! grep -qE "$$re" $$out || { echo "WRONG   $$r ($(1)): a line matches forbidden '$$re'"; fail=1; };; \
	      *) grep -qE "$$re" $$out || { echo "WRONG   $$r ($(1)): no line matches '$$re'"; fail=1; };; \
	      esac; \
	    done < $$must; \
	  fi; \
	  if [ ! -f $$exp ]; then \
	    echo "MISSING $$r ($(1)): no $$(basename $$exp); output:"; \
	    sed 's/^/    /' $$out; fail=1; \
	  elif diff -u $$exp $$out; then echo "ok      $$r ($(1))"; \
	  else echo "FAIL    $$r ($(1))"; fail=1; fi; \
	done; exit $$fail
endef

gdb: $(foreach r,$(GDB_RUNS),$(OUT)/$(r).gdb.out)
	$(call CHECK,gdb,$(GDB_RUNS))

lldb: $(foreach r,$(LLDB_RUNS),$(OUT)/$(r).lldb.out)
	$(call CHECK,lldb,$(LLDB_RUNS))

gdb-show: $(foreach r,$(GDB_RUNS),$(OUT)/$(r).gdb.out)
	@for r in $(GDB_RUNS); do echo "== gdb $$r"; cat $(OUT)/$$r.gdb.out; done

lldb-show: $(foreach r,$(LLDB_RUNS),$(OUT)/$(r).lldb.out)
	@for r in $(LLDB_RUNS); do echo "== lldb $$r"; cat $(OUT)/$$r.lldb.out; done

gdb-accept: $(foreach r,$(GDB_RUNS),$(OUT)/$(r).gdb.out)
	@for r in $(GDB_RUNS); do cp $(OUT)/$$r.gdb.out $(HERE)/$$r.gdb.expected; \
	  echo "recorded $$r.gdb.expected"; done

lldb-accept: $(foreach r,$(LLDB_RUNS),$(OUT)/$(r).lldb.out)
	@for r in $(LLDB_RUNS); do cp $(OUT)/$$r.lldb.out $(HERE)/$$r.lldb.expected; \
	  echo "recorded $$r.lldb.expected"; done

clean:
	rm -rf $(OUT)
