# make            the static and the shared library, in build/
# make check      the tests (make check-asan, check-ubsan, check-tsan: the same under the sanitizers)
# make preload    real programs running on this allocator (Linux: LD_PRELOAD)
# make bench      the benchmark
CC ?= cc
OPT ?= -O2
WARN = -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wpointer-arith
# (without -fno-builtin-* the compiler turns our own malloc + memset into a call to calloc, which is this function)
NOBUILTIN = -fno-builtin-malloc -fno-builtin-calloc -fno-builtin-realloc -fno-builtin-free -fno-builtin-aligned_alloc
CFLAGS += -std=gnu11 $(OPT) -g $(WARN) $(NOBUILTIN) -Iinclude -pthread
B = build
ifeq ($(shell uname),Darwin)
SHARED = $(B)/libkmalloc.dylib
SHFLAGS = -dynamiclib
else
SHARED = $(B)/libkmalloc.so
SHFLAGS = -shared -Wl,-Bsymbolic-functions
endif
TESTS = test_api test_fuzz test_threads

all: $(B)/libkmalloc.a $(SHARED)

$(B)/kmalloc.o: src/kmalloc.c include/kmalloc.h | $(B)
	$(CC) $(CFLAGS) -c -o $@ src/kmalloc.c
$(B)/libkmalloc.a: $(B)/kmalloc.o
	rm -f $@
	ar rcs $@ $<
$(SHARED): src/kmalloc.c src/override.inc include/kmalloc.h | $(B)
	$(CC) $(CFLAGS) -fPIC -DKM_OVERRIDE $(SHFLAGS) -o $@ src/kmalloc.c
$(B)/%: tests/%.c tests/check.h $(B)/libkmalloc.a
	$(CC) $(CFLAGS) -o $@ $< $(B)/libkmalloc.a
$(B)/bench: bench/bench.c | $(B)
	$(CC) -std=gnu11 -O2 -g $(WARN) -fno-builtin -pthread -o $@ $<
$(B):
	mkdir -p $(B)

check: $(addprefix $(B)/,$(TESTS))
	@set -e; for t in $(TESTS); do $(B)/$$t; done

check-asan:
	$(MAKE) check B=build/asan OPT="-O1 -fsanitize=address -fno-omit-frame-pointer"
check-ubsan:
	$(MAKE) check B=build/ubsan OPT="-O1 -fsanitize=undefined -fno-sanitize-recover=all"
check-tsan:
	$(MAKE) check B=build/tsan OPT="-O1 -fsanitize=thread"

preload: all $(B)/bench
	python3 tests/preload.py $(SHARED)
bench: all $(B)/bench
	python3 bench/compare.py $(SHARED)
clean:
	rm -rf build
.PHONY: all check check-asan check-ubsan check-tsan preload bench clean
