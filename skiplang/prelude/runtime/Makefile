MEMSIZE32=1073741824

# -I. lets the vendored Ryu sources (ryu/*.c) and string.c resolve
# `#include "ryu/..."` (upstream builds with its repo root on the include path).
CFLAGS += -I. -Werror -Wall -Wextra -Wno-sign-conversion -Wno-sometimes-uninitialized -Wno-c2x-extensions -Wsign-compare -Wextra-semi-stmt -fstrict-flex-arrays=3
# To add: -Wcast-align -Wcast-qual -Wimplicit-int-conversion -Wmissing-noreturn -Wpadded -Wreserved-identifier -Wshorten-64-to-32 -Wtautological-unsigned-zero-compare
# -Watomic-implicit-seq-cst ?
# If using -Weverything, you may want to add -Wno-declaration-after-statement -Wno-missing-prototypes -Wno-missing-variable-declarations -Wno-shadow -Wno-strict-prototypes -Wno-zero-length-array -Wno-unreachable-code-break -Wno-unreachable-code-return
CC32FLAGS=-DSKIP32 --target=wasm32 -emit-llvm -nostdlibinc -fwasm-exceptions -mllvm -wasm-use-legacy-eh=false $(CFLAGS)
CC64FLAGS=-DSKIP64 $(CFLAGS)

CFILES=\
	blake3.c \
	copy.c \
	free.c \
	gc_heap.c \
	hash.c \
	hashtable.c \
	intern.c \
	memory.c \
	obstack.c \
	runtime.c \
	ryu/d2s.c \
	ryu/s2d.c \
	stdlib.c \
	stack.c \
	string.c \
	telemetry.c \
	native_eq.c \
	splitmix64.c \
	xoroshiro128plus.c \
	xxh3.c \
	xxhash64.c

NATIVE_FILES=\
	consts.c \
	palloc.c \
	posix.c \
	runtime_cli_default.c

# Standalone non-pre-LTO archive member(s) kept strictly in libskip_runtime64.a
# for linking pre-#2200 stage0 bootstrap binaries; excluded from CFILES so
# libskip_runtime32.bc, libskip_runtime64.bc, and libskip_runtime64_c_lto.o
# stay identical to prelude/Skargo.toml.
STAGE0_COMPAT_OBJS=context_sync.o

CFILES32=$(CFILES) runtime32_specific.c
BCFILES32=magic.bc $(CFILES32:.c=.bc)
CFILES64=$(CFILES) $(NATIVE_FILES)
BCFILES64=$(CFILES64:.c=.bc64)
OFILES=$(CFILES:.c=.o)
ONATIVE_FILES=$(NATIVE_FILES:.c=.o)

# Auto-generated header dependencies (-MMD -MP) with per-target .d files so
# parallel builds of %.o, %.bc, and %.bc64 never race on the same .d path
# (#1493). Kept out of CFLAGS because callers pass CFLAGS on the command line,
# which would override a `CFLAGS +=` here.
DEPFLAGS=-MMD -MP -MF $@.d -MT $@
DEPFILES=$(addsuffix .d,$(OFILES) $(ONATIVE_FILES) $(STAGE0_COMPAT_OBJS) runtime64_specific.o stacktrace.o parallel_map.o $(BCFILES32) $(BCFILES64))
LBT_CONFIG_DIR=$(if $(filter Darwin,$(shell uname -s)),libbacktrace_config/darwin,libbacktrace_config/linux)
PRELTO_OPT_FLAG=$(or $(lastword $(filter -O0 -O1 -O2 -O3 -Os -Oz,$(CFLAGS))),-O3)

.PHONY: default
default: libskip_runtime64.a libskip_runtime32.bc

# Only the wasm runtime uses SKIP_get_version(): native persistent files are
# keyed on the executable's build-id (palloc.c).
magic.c:
	date | cksum | awk '{print "unsigned long version = " $$1 ";"}' > magic.c
	echo "int SKIP_get_version() { return (int)version; }" >> magic.c

libskip_runtime32.bc: $(BCFILES32)
	llvm-link $(BCFILES32) -o $@

libskip_runtime64.bc: $(BCFILES64)
	llvm-link $(BCFILES64) -o $@

libskip_runtime64_c_lto.o: libskip_runtime64.bc
	opt $(PRELTO_OPT_FLAG) $< -o libskip_runtime64.opt.bc
	clang $(CC64FLAGS) -fno-lto -Wno-override-module -Wno-unused-command-line-argument -ffunction-sections -fdata-sections -mllvm -trap-unreachable -mllvm -no-trap-after-noreturn -c libskip_runtime64.opt.bc -o $@

memory.bc memory.bc64: alloc_size_classes.h
palloc.o palloc.bc64: alloc_size_classes.h rapidhash.h

%.bc: %.c
	clang $(CC32FLAGS) $(DEPFLAGS) -o $@ -c $<

%.bc64: %.c
	clang $(CC64FLAGS) -emit-llvm $(DEPFLAGS) -o $@ -c $<

ifeq ($(PRELTO),1)
RUNTIME64_C_OBJS=libskip_runtime64_c_lto.o
else
RUNTIME64_C_OBJS=$(OFILES) $(ONATIVE_FILES)
endif

# skc bundles this archive into libstd.sklib, and the bootstrap skc predates
# the arparser fix for the member names of Apple's BSD-format archives, so
# build a GNU-format one on macOS. Use llvm-ar on all platforms so the symbol
# index stays valid if objects contain LLVM bitcode (LTO).
ifeq ($(shell uname -s),Darwin)
libskip_runtime64.a: $(RUNTIME64_C_OBJS) $(STAGE0_COMPAT_OBJS) runtime64_specific.o stacktrace.o parallel_map.o
	rm -f $@
	llvm-ar --format=gnu rcs $@ $^
else
libskip_runtime64.a: $(RUNTIME64_C_OBJS) $(STAGE0_COMPAT_OBJS) runtime64_specific.o stacktrace.o parallel_map.o
	rm -f $@
	llvm-ar rcs $@ $^
endif

runtime64_specific.o stacktrace.o parallel_map.o: %.o: %.cpp runtime64_support.h
	clang++ -std=c++11 $(CC64FLAGS) -I$(LBT_CONFIG_DIR) -I../libbacktrace $(DEPFLAGS) -o $@ -c $<

%.o: %.c
	clang $(CC64FLAGS) $(DEPFLAGS) -o $@ -c $<

-include $(DEPFILES)

.PHONY: clean
clean:
	rm -f *.o *.d *.o.d *.bc *.bc.d *.bc64 *.bc64.d ryu/*.o ryu/*.d ryu/*.o.d ryu/*.bc ryu/*.bc.d ryu/*.bc64 ryu/*.bc64.d magic.c .runtime64-flags libskip_runtime64.a libskip_runtime64.bc libskip_runtime64.opt.bc libskip_runtime32.bc
