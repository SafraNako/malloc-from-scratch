# malloc-from-scratch

A **general-purpose memory allocator** written from scratch in C: `malloc`, `calloc`, `realloc`, `free` and their relatives, with thread caches, blocks from
one byte to whatever the machine has, memory that goes back to the system, and checks that stop a program at a double free or a write to freed memory.
One file of about 1,100 lines, no dependencies, for 64-bit Linux and macOS.

It can take the place of the system's allocator in programs that are already built.  That is also how it is tested: compilers, databases, language runtimes
and **CPython's own test suite** run on it, and must behave as they always do.

```
$ make
$ LD_PRELOAD=$PWD/build/libkmalloc.so KMALLOC_STATS=1 python3 -c 'print(len([str(i) for i in range(10**6)]))'
$ DYLD_INSERT_LIBRARIES=$PWD/build/libkmalloc.dylib ...                      # macOS, for programs it does not protect
```

Or call it by its own names, next to the system's: link `build/libkmalloc.a` and use `km_malloc`, `km_free`, ... from [`include/kmalloc.h`](include/kmalloc.h).

| variable | meaning |
|---|---|
| `KMALLOC_STATS=1` | print a line of statistics when the program ends (any other value: the name of a file to add the line to) |
| `KMALLOC_JUNK=1` | fill memory with `0xA5` when it is given out and `0x5A` when a small object comes back, to bring out reads of uninitialised or freed memory |

## How it works

Memory comes from the system in **segments** of 4 MiB that start at a multiple of 4 MiB, so clearing the low bits of any pointer finds the head of its segment.
The head describes each of the segment's 256 **pages** of 16 KiB.  No size is stored in front of a block; `free(p)` looks it up there.

| request | served from |
|---|---|
| small, up to 32 KiB | rounded up to one of 40 **size classes** (at most a fifth is wasted above 128 bytes); a run of pages is cut into objects of one class, a *slab* |
| large, up to 1 MiB | a run of pages of its own: the shortest free run that is long enough, split, and joined with its free neighbours when it comes back |
| huge | a mapping of its own; it grows without copying where the system allows that (`mremap` on Linux, more pages right behind it on macOS) |

**Threads.**  Each thread keeps a cache of free objects per class and works from it without any lock.  When a cache is empty or full, a batch of objects moves
to or from the shared slabs, under one lock per class; runs of pages have one more lock.  An object may be freed by any thread.  When a thread ends its
cache is given back.  `fork` takes all locks first, so that a child of a program with threads finds them free.

**Giving memory back.**  A segment that is wholly free is unmapped, except one.  Free pages inside other segments are handed to the kernel (`madvise`) when more
than 32 MiB of them have piled up.

**Mistakes in the program.**  A free object holds the link to the next one, scrambled with a secret, and a tag made from another secret and its address.  A pointer
given to `free` must be exactly the start of a block.  So these end the program with a message instead of corrupting it silently:

```
kmalloc: double free: 0x00000001034dd7d0
kmalloc: free of an invalid pointer (or a double free): 0x00000001036a0000
kmalloc: a free object was overwritten (write after free, or overflow): 0x00000001034dd6b0
```

This finds many mistakes, not all: see the limits below, and use AddressSanitizer to hunt for bugs.

## How it was checked

* **Real programs** ([`tests/preload.py`](tests/preload.py)).  17 jobs for programs such as gcc, g++, Python, Perl, Ruby, Node, SQLite, git, a parallel `sort`, `xz` and OpenSSL
  run on the system's allocator and on this one, and again with memory filled with junk.  Output and exit status must be the same, byte for byte.  The library
  writes a line to a file when a process ends, to prove that it was in use; without one the run does not count.
* **CPython's own tests.**  38 of its test modules, about 11,000 tests (types, text, compression, threads, `fork`, subprocesses, asyncio, multiprocessing, ctypes),
  pass with `PYTHONMALLOC=malloc`, which makes every Python object come from here.
* **Random operations against an independent account** ([`tests/test_fuzz.c`](tests/test_fuzz.c)).  Every block is filled with a pattern; blocks must not change, overlap, or lose
  bytes in `realloc`, and `calloc` must give zeros.  In between, the allocator checks its own structures.  In the threaded part, blocks are freed by whichever
  thread happens to pick them up.
* **AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer** on all of the tests.
* **The tests themselves** ([`tests/mutants.py`](tests/mutants.py)).  30 bugs are put into the allocator, one at a time, and the tests must notice each: a lock left held in a forked child,
  a neighbour not joined, `errno` changed, a page wrongly believed to be zero.
* CI runs the tests on x86-64 and ARM Linux with glibc, on Alpine with musl, and on an ARM Mac (whose pages are 16 KiB, not 4); they were also run on an Intel Mac.
  Replacing the allocator of finished programs was tried on Linux (x86-64) and on the Intel Mac only.

### What the checks found

* **Growing a huge block on macOS copied it every time**, which made a growing array over 100 times slower than on the system's allocator.  The tests all passed;
  the benchmark showed it.  It now asks for the addresses behind the block, without `MAP_FIXED`, so that it can never land on somebody else's memory.
* **Two of the 30 planted bugs went unnoticed at first**: a run of pages wrongly believed to be zero after joining (`calloc` would have returned old data), and the leak of a
  700-byte cache with every thread that ends.  Both now have a test, and the first version of one of those tests did not work either; only the mutant showed that.
* **The benchmark reported its launcher's memory.**  On Linux `ru_maxrss` survives `exec`, so every small workload seemed to need the same 11 MiB as the Python script that
  had started it.

## Speed

Millions of `malloc`/`realloc`/`free` calls per second, and in brackets the peak resident memory in MiB, on a GitHub Actions runner (Ubuntu 24.04, x86-64):

| workload | glibc | **this one** | jemalloc | mimalloc | tcmalloc |
|---|---:|---:|---:|---:|---:|
| one small size, again and again | 252 (1.6) | **229 (2.0)** | 346 (4.4) | 237 (2.4) | 321 (7.5) |
| 20,000 live objects of mixed sizes, replaced at random | 59.1 (7.8) | **90.7 (9.1)** | 132 (11.2) | 158 (9.7) | 172 (14.5) |
| building and felling trees | 131 (3.6) | **132 (2.9)** | 148 (5.4) | 270 (3.3) | 157 (8.4) |
| an array growing to 6 MB by eighths | 33.6 (1.9) | **0.15 (3.7)** | 0.114 (31.0) | 0.108 (16.3) | 0.15 (22.3) |
| blocks of 20 to 500 KB | 0.535 (14.5) | **3.92 (17.8)** | 2.27 (19.9) | 2.98 (21.1) | 3.01 (35.1) |
| mixed sizes in 4 threads | 145 (26.8) | **178 (29.4)** | 291 (31.8) | 224 (31.5) | 325 (36.0) |
| allocated by one thread, freed by another (4 threads) | 91.3 (2.6) | **199 (4.2)** | 282 (6.5) | 98.5 (3.8) | 340 (11.2) |

So it is mostly faster than glibc, and on small objects behind the allocators that people choose for speed.

Read it with care: it is a shared machine, and these are small programs that do nothing but allocate.  The growing array is glibc's best case: the only block at the end of
its heap, which it can extend on the spot and keep afterwards.  The others, this one included, move it to a mapping and give that back every time.  Run it yourself with `make bench`; it includes jemalloc, mimalloc and
tcmalloc if they are installed.

## Not done, and limits

* Detection is partial.  An overflow is noticed only if it reaches the first 16 bytes of a *free* object, and only when that object is used again.  A stale pointer whose object
  has been given to somebody else looks valid.  There are no guard pages, no quarantine and no random placement.  This is not a hardened allocator.
* Freed small objects stay in the cache of the thread that freed them (up to 64 KiB, or 4 objects, per class) until the thread uses them, ends, or calls `km_thread_flush`.
* A slab is returned only when all of its objects are free, so one long-lived object keeps up to 256 KiB.
* On macOS memory given back with `MADV_FREE` still counts as the program's until the kernel wants it.
* All threads share one set of slabs; there are no per-processor arenas and nothing is aware of NUMA.
* 64-bit only, addresses up to 48 bits.  Windows is not supported.
* glibc's `mallinfo`, `mallopt` and `malloc_trim` are not replaced, and speak of glibc's own, unused heap.
* On macOS, `DYLD_INSERT_LIBRARIES` has no effect on programs that the system protects, such as those in `/usr/bin`.

## Commands

```
make            build/libkmalloc.a and the shared library
make check      the tests; check-asan, check-ubsan and check-tsan run them under the sanitizers
make preload    real programs
make bench      the benchmark
python3 tests/mutants.py
build/test_fuzz SEED OPERATIONS THREADS
```

## License

MIT
