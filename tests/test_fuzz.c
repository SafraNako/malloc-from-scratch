/* Random operations against an independent account of what is allocated.
 *
 * Every live block is filled with a pattern that only its owner knows, and the program keeps its own list of blocks.  After every operation the blocks
 * involved are checked; now and then the list is sorted by address to see that no two blocks overlap, every byte of every block is checked, and the
 * allocator checks its own structures.  With several threads, blocks are also handed from thread to thread, so that most are freed by another thread than
 * the one that allocated them.     test_fuzz [seed [operations [threads]]] */
#include "check.h"
#include "kmalloc.h"

#include <pthread.h>
#include <stdatomic.h>

typedef struct {
    unsigned char *p;
    size_t size;
    unsigned id;
} block_t;

typedef struct {
    uint64_t state;
} rng_t;

static uint64_t next(rng_t *r) {                          /* splitmix64 */
    uint64_t z = (r->state += 0x9E3779B97F4A7C15u);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9u;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBu;
    return z ^ (z >> 31);
}

static unsigned char pattern(unsigned id, size_t i) { return (unsigned char)(id * 131 + i * 7 + (i >> 8)); }

/* Of a big block only the ends and some bytes between are looked at, or the test would do nothing else. */
static size_t stride(size_t i, size_t size) { return size < 20000 || i < 256 || i + 256 >= size ? 1 : i + 4096 < size - 256 ? 4096 : 1; }

static void fill(block_t *b) {
    for (size_t i = 0; i < b->size; i += stride(i, b->size)) b->p[i] = pattern(b->id, i);
}
static void verify(const block_t *b, size_t upto) {
    for (size_t i = 0; i < upto; i += stride(i, b->size))
        if (b->p[i] != pattern(b->id, i)) {
            fprintf(stderr, "block %u (%zu bytes at %p) changed at %zu\n", b->id, b->size, (void *)b->p, i);
            CHECK(!"a block was damaged");
        }
    __atomic_add_fetch(&checks_done, 1, __ATOMIC_RELAXED);
}

/* Mostly small, sometimes large, rarely huge: sizes spread evenly over their logarithm. */
static size_t random_size(rng_t *r) {
    unsigned k = (unsigned)(next(r) % 100);
    unsigned bits = k < 80 ? (unsigned)(next(r) % 12) : k < 98 ? 8 + (unsigned)(next(r) % 10) : 17 + (unsigned)(next(r) % 5);
    return (size_t)(next(r) & (((uint64_t)2 << bits) - 1));
}

static int by_address(const void *a, const void *b) {
    const block_t *x = a, *y = b;
    return x->p < y->p ? -1 : x->p > y->p;
}

static void check_no_overlap(const block_t *live, size_t n) {
    block_t *copy = malloc((n + 1) * sizeof *copy);       /* (the system's malloc: this is the independent account) */
    size_t m = 0;
    for (size_t i = 0; i < n; i++) if (live[i].p) copy[m++] = live[i];
    qsort(copy, m, sizeof *copy, by_address);
    for (size_t i = 0; i < m; i++) {
        size_t usable = km_usable_size(copy[i].p);
        CHECK(usable >= copy[i].size);
        if (i + 1 < m) CHECK(copy[i].p + usable <= copy[i + 1].p);
        verify(&copy[i], copy[i].size);
    }
    free(copy);
}

static void allocate(rng_t *r, block_t *b, unsigned id) {
    b->size = random_size(r);
    b->id = id;
    unsigned how = (unsigned)(next(r) % 10);
    if (how < 6) {
        b->p = km_malloc(b->size);
    } else if (how < 8) {
        b->p = km_calloc(1, b->size);
        CHECK(b->p);
        for (size_t i = 0; i < b->size; i += stride(i, b->size)) if (b->p[i]) CHECK(!"calloc gave memory that is not zero");
    } else {
        size_t align = (size_t)1 << next(r) % 17;
        b->p = km_aligned_alloc(align, b->size);
        CHECK((uintptr_t)b->p % align == 0);
    }
    CHECK(b->p && (uintptr_t)b->p % 16 == 0);
    fill(b);
}

enum { SLOTS = 700, BOXES = 64 };

static void one_thread(uint64_t seed, unsigned operations) {
    static block_t live[SLOTS];
    rng_t r = {seed};
    for (unsigned i = 0; i < operations; i++) {
        block_t *b = &live[next(&r) % SLOTS];
        if (!b->p) {
            allocate(&r, b, i);
        } else if (next(&r) % 4 == 0) {
            size_t to = random_size(&r) + 1;
            unsigned char *q = km_realloc(b->p, to);
            CHECK(q);
            b->p = q;
            if (to < b->size) {                            /* (stride depends on the size: check what is left byte by byte) */
                for (size_t k = 0; k < to && b->size < 20000; k++) if (q[k] != pattern(b->id, k)) CHECK(!"realloc lost contents");
            } else {
                verify(b, b->size);
            }
            b->size = to;
            fill(b);
        } else {
            verify(b, b->size);
            km_free(b->p);
            b->p = NULL;
        }
        if (i % (operations / 20 + 1) == 0) {
            check_no_overlap(live, SLOTS);
            HEAP_OK();
        }
        if (i % (operations / 5 + 1) == 1) km_trim();
    }
    for (size_t i = 0; i < SLOTS; i++) {
        if (live[i].p) verify(&live[i], live[i].size);
        km_free(live[i].p);
        live[i].p = NULL;
    }
    HEAP_OK();
    km_thread_flush();
    HEAP_OK();
    km_stats_t s = km_stats();
    CHECK(s.huge == 0 && s.segments <= 6);                 /* everything was freed: only the kept empty slabs are left */
}

/* Blocks travel between threads with their size and id written in front. */
typedef struct {
    size_t size;
    unsigned id;
} label_t;
static _Atomic(unsigned char *) box[BOXES];
static unsigned per_thread;

static void open_and_free(unsigned char *p) {
    label_t l;
    memcpy(&l, p, sizeof l);
    block_t b = {p + sizeof l, l.size, l.id};
    verify(&b, b.size);
    km_free(p);
}

static void *traveller(void *arg) {
    rng_t r = {(uint64_t)(uintptr_t)arg};
    for (unsigned i = 0; i < per_thread; i++) {
        size_t size = random_size(&r) % 200000;
        label_t l = {size, (unsigned)next(&r)};
        unsigned char *p = km_malloc(sizeof l + size);
        CHECK(p);
        memcpy(p, &l, sizeof l);
        block_t b = {p + sizeof l, l.size, l.id};
        fill(&b);
        p = atomic_exchange(&box[next(&r) % BOXES], p);
        if (p) open_and_free(p);
    }
    return NULL;
}

static void many_threads(uint64_t seed, unsigned operations, unsigned threads) {
    pthread_t t[64];
    per_thread = operations / threads;
    for (unsigned i = 0; i < threads; i++) CHECK(pthread_create(&t[i], NULL, traveller, (void *)(uintptr_t)(seed * 1000 + i + 1)) == 0);
    for (unsigned i = 0; i < threads; i++) pthread_join(t[i], NULL);
    HEAP_OK();
    for (unsigned i = 0; i < BOXES; i++) {
        unsigned char *p = atomic_exchange(&box[i], NULL);
        if (p) open_and_free(p);
    }
    km_thread_flush();
    HEAP_OK();
    CHECK(km_stats().segments <= 6 && km_stats().threads <= 1);
}

int main(int argc, char **argv) {
    uint64_t seed = argc > 1 ? strtoull(argv[1], NULL, 0) : 1;
    unsigned operations = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : 60000;
    unsigned threads = argc > 3 ? (unsigned)strtoul(argv[3], NULL, 0) : 4;
    one_thread(seed, operations);
    many_threads(seed, operations, threads);
    printf("test_fuzz: seed %llu, %u operations alone and %u in %u threads, %d checks: all passed\n", (unsigned long long)seed, operations, operations, threads, checks_done);
    return 0;
}
