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
	context_sync.c \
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

CFILES32=$(CFILES) runtime32_specific.c
BCFILES32=magic.bc $(CFILES32:.c=.bc)
CFILES64=$(CFILES) $(NATIVE_FILES)
BCFILES64=$(CFILES64:.c=.bc64)
OFILES=$(CFILES:.c=.o)
ONATIVE_FILES=$(NATIVE_FILES:.c=.o)

# Auto-generated header dependencies (-MMD -MP), so editing runtime.h or
# another header rebuilds the objects that include it instead of silently
# relinking stale ones (#1493). Kept out of CFLAGS because callers pass
# CFLAGS on the command line, which would override a `CFLAGS +=` here.
DEPFLAGS=-MMD -MP
DEPFILES=$(OFILES:.o=.d) $(ONATIVE_FILES:.o=.d) runtime64_specific.d parallel_map.d $(BCFILES32:.bc=.d) $(BCFILES64:.bc64=.d)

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
	opt -O3 $< -o libskip_runtime64.opt.bc
	clang -O3 -Wno-override-module -mllvm -trap-unreachable -mllvm -no-trap-after-noreturn -c libskip_runtime64.opt.bc -o $@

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
libskip_runtime64.a: $(RUNTIME64_C_OBJS) runtime64_specific.o parallel_map.o
	rm -f $@
	llvm-ar --format=gnu rcs $@ $^
else
libskip_runtime64.a: $(RUNTIME64_C_OBJS) runtime64_specific.o parallel_map.o
	rm -f $@
	llvm-ar rcs $@ $^
endif

runtime64_specific.o parallel_map.o: %.o: %.cpp runtime64_support.h
	clang++ -std=c++11 $(CC64FLAGS) $(DEPFLAGS) -o $@ -c $<

%.o: %.c
	clang $(CC64FLAGS) $(DEPFLAGS) -o $@ -c $<

-include $(DEPFILES)

.PHONY: clean
clean:
	rm -f *.o *.d *.bc *.bc64 ryu/*.o ryu/*.d ryu/*.bc ryu/*.bc64 magic.c libskip_runtime64.a libskip_runtime64.bc libskip_runtime64.opt.bc libskip_runtime32.bc
