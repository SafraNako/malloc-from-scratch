#!/usr/bin/env python3
"""Do the tests notice?  Each entry below is a bug, put into a copy of the allocator on purpose; the test programs must then fail.

A test suite that passes says little unless it is known to fail when it should.  A mutant that survives is a hole in the tests (or a change that makes no
difference).   python3 tests/mutants.py [workers [part of a name]]"""
import os
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
SOURCE = open(os.path.join(ROOT, "src", "kmalloc.c")).read()
OUT = os.path.join(ROOT, "build", "mutants")
TESTS = ["test_api", "test_fuzz", "test_threads"]
CC = os.environ.get("CC", "cc")
FLAGS = ["-std=gnu11", "-O1", "-w", "-pthread", "-fno-builtin-malloc", "-fno-builtin-calloc", "-fno-builtin-realloc", "-fno-builtin-free", "-I" + os.path.join(ROOT, "include")]

MUTANTS = [
    ("a size class that is too small", "& 3);\n}", "& 1);\n}"),
    ("one object too many in a slab", "s->used < s->capacity) {\n            object_t", "s->used <= s->capacity) {\n            object_t"),
    ("a full slab stays in the list", "if (s->used == s->capacity) {", "if (0) {"),
    ("a slab that has room again is not listed", "if (!s->listed) {\n            list_add", "if (0) {\n            list_add"),
    ("empty slabs are never given back", "if (ct->empty >= 1) {", "if (0) {"),
    ("no joining with the span behind", "if (after < SEG_PAGES && seg->pages[after].state == ST_FREE && seg->pages[after].first == after) {", "if (0) {"),
    ("no joining with the span in front", "if (a->state == ST_FREE && index_of_span(a) + a->npages == i) {", "if (0) {"),
    ("joining with a neighbour that is in use", "if (a->state == ST_FREE && index_of_span(a)", "if (a->state != ST_HEADER && index_of_span(a)"),
    ("the rest of a split span is called zero", "rest->zeroed = s->zeroed;", "rest->zeroed = 1;"),
    ("a freed span is still called zero", "s->zeroed = 0;\n    s->dirty = 1;\n    s->state", "s->dirty = 1;\n    s->state"),
    ("a joined span is still called zero", "a->zeroed = 0;", ""),
    ("free segments are never unmapped", "if (heap.free_segments >= KEEP_FREE_SEGMENTS) {", "if (0) {"),
    ("the search starts at spans that are too short", "bits &= ~(uint64_t)0 << (want % 64);", ""),
    ("page alignment is ignored", "unsigned lead = (align - index_of_span(s) % align) % align;", "unsigned lead = 0;"),
    ("a dying thread keeps its objects", "        cache_flush(t);\n        pthread_mutex_lock(&heap.lock);\n        t->next", "        pthread_mutex_lock(&heap.lock);\n        t->next"),
    ("a dying thread's cache is not reused", "heap.unused_caches = t;", ""),
    ("the locks stay held in a forked child", "    pthread_mutex_init(&heap.lock, NULL);\n    for (unsigned c = 0; c < NUM_CLASSES; c++) pthread_mutex_init(&central[c].lock, NULL);\n}", "}"),
    ("the tag of an object is not cleared", "    o->tag = 0;\n", ""),
    ("the tag of an object is not checked", "if (unlikely(o->tag != tag_for(o))) die", "if (0) die"),
    ("a double free is not noticed", "if (unlikely(o->tag == tag_for(o))) die(\"double free\", p);", ""),
    ("the count of a full cache is not lowered", "b->count -= class_info[c].batch;", ""),
    ("a huge block with a big alignment is not registered", "if (offset == SEG) bit_set(seg_behind, (char *)h + SEG);", ""),
    ("a freed huge block stays registered", "    size_t total = h->huge_size;\n    bit_clear(seg_known, h);", "    size_t total = h->huge_size;"),
    ("a grown block does not own its new pages", "for (unsigned k = after; k < i + n; k++) seg->pages[k].first = (uint16_t)i;", ""),
    ("calloc multiplies without looking", "if (unlikely(__builtin_mul_overflow(count, size, &total))) return fail();\n    if (likely(total", "total = count * size;\n    if (likely(total"),
    ("calloc trusts every large block to be zero", "if (p && !zeroed) memset(p, 0, total);", ""),
    ("realloc copies too little", "memcpy(q, p, size < old ? size : old);", "memcpy(q, p, (size < old ? size : old) / 2);"),
    ("a pointer into the middle of an object is accepted", "i * class_info[s->cls].size == in && ", ""),
    ("failure does not set errno", "    errno = ENOMEM;\n    return NULL;\n}", "    return NULL;\n}"),
    ("posix_memalign changes errno", "    errno = saved;                                      /* the error is the return value; errno is left alone */\n", ""),
]


limit = {}


def build(d, source):
    """The allocator as given, linked with the test programs (which are compiled once)."""
    os.makedirs(d, exist_ok=True)
    src, obj = os.path.join(d, "kmalloc.c"), os.path.join(d, "kmalloc.o")
    with open(src, "w") as fh:
        fh.write(source)
    subprocess.run([CC, *FLAGS, "-c", "-o", obj, src], check=True)
    for t in TESTS:
        subprocess.run([CC, "-pthread", "-o", os.path.join(d, t), os.path.join(OUT, t + ".o"), obj], check=True)


def run(d, t, timeout):
    return subprocess.run([os.path.join(d, t)] + (["7", "30000"] if t == "test_fuzz" else []), capture_output=True, text=True, timeout=timeout, errors="replace")


def prepare():
    """The unchanged allocator must pass; how long it takes says when to call a mutant hung."""
    os.makedirs(OUT, exist_ok=True)
    for t in TESTS:
        subprocess.run([CC, *FLAGS, "-c", "-o", os.path.join(OUT, t + ".o"), os.path.join(ROOT, "tests", t + ".c")], check=True)
    d = os.path.join(OUT, "none")
    build(d, SOURCE)
    for t in TESTS:
        start = time.monotonic()
        p = run(d, t, 300)
        if p.returncode:
            sys.exit("%s fails without any mutation:\n%s" % (t, p.stderr))
        limit[t] = max(15, 12 * (time.monotonic() - start))


def try_one(item):
    number, (name, old, new) = item
    if SOURCE.count(old) != 1:
        return name, "STALE (the text to change occurs %d times)" % SOURCE.count(old), False
    d = os.path.join(OUT, str(number))
    build(d, SOURCE.replace(old, new))
    for t in TESTS:
        try:
            p = run(d, t, limit[t])
        except subprocess.TimeoutExpired:
            return name, "caught by %s: it hangs" % t, True
        if p.returncode:
            lines = [x for x in p.stderr.splitlines() if x.strip()]
            return name, "caught by %s: %s" % (t, (lines[-1] if lines else "signal %d" % -p.returncode).split("tests/../")[-1][-100:]), True
    return name, "SURVIVED", False


def main():
    workers = int(sys.argv[1]) if len(sys.argv) > 1 else os.cpu_count() or 2
    chosen = [(i, m) for i, m in enumerate(MUTANTS) if len(sys.argv) < 3 or sys.argv[2] in m[0]]
    prepare()
    with ThreadPoolExecutor(workers) as pool:
        results = list(pool.map(try_one, chosen))
    for name, verdict, _ in results:
        print("%-55s %s" % (name, verdict))
    caught = sum(ok for _, _, ok in results)
    print("%d of %d mutants caught" % (caught, len(results)))
    return 0 if caught == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
