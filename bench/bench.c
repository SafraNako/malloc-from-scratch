/* Workloads for whatever malloc the program is running on.  bench/compare.py runs it on several.     bench <workload> <scale>
 * Prints: operations per second, and the most memory the process ever had resident (in KiB). */
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}
static uint64_t rnd(uint64_t *s) {                         /* xorshift64* */
    *s ^= *s >> 12, *s ^= *s << 25, *s ^= *s >> 27;
    return *s * 0x2545F4914F6CDD1Du;
}
static void *get(size_t n) {
    char *p = malloc(n);
    if (!p) abort();
    p[0] = p[n - 1] = 1;
    return p;
}

/* The same small size again and again: the fast path and nothing else. */
static long pairs(long n) {
    for (long i = 0; i < n; i++) free(get(64));
    return 2 * n;
}
/* A few thousand live objects of mixed small sizes, replaced at random: an ordinary program. */
static long mixed(long n) {
    enum { LIVE = 20000 };
    void **p = calloc(LIVE, sizeof *p);
    uint64_t s = 1;
    for (long i = 0; i < n; i++) {
        uint64_t r = rnd(&s);
        size_t k = r % LIVE;
        free(p[k]);
        p[k] = get(16 + (size_t)(r >> 32) % (r >> 60 ? 256 : 4000));
    }
    for (int i = 0; i < LIVE; i++) free(p[i]);
    free(p);
    return 2 * n;
}
/* Build a tree of small nodes and take it down, over and over: many objects at a time. */
typedef struct node {
    struct node *a, *b;
} node_t;
static node_t *tree(int depth) {
    node_t *t = get(sizeof *t);
    t->a = depth ? tree(depth - 1) : NULL;
    t->b = depth ? tree(depth - 1) : NULL;
    return t;
}
static void fell(node_t *t) {
    if (t->a) fell(t->a), fell(t->b);
    free(t);
}
static long trees(long n) {
    for (long i = 0; i < n; i++) fell(tree(15));
    return n * 2 * ((2 << 15) - 1);
}
/* Arrays that grow a little at a time, up to a few megabytes. */
static long growing(long n) {
    long ops = 0;
    for (long i = 0; i < n; i++) {
        char *p = NULL;
        for (size_t size = 64; size < 6000000; size += size / 8 + 64, ops++) {
            p = realloc(p, size);
            if (!p) abort();
            p[size - 1] = 1;
        }
        free(p);
    }
    return ops;
}
/* Blocks of 20 KiB to 500 KiB, written all over. */
static long large(long n) {
    void *p[32] = {0};
    uint64_t s = 1;
    for (long i = 0; i < n; i++) {
        uint64_t r = rnd(&s);
        size_t size = 20000 + (size_t)(r >> 20) % 480000;
        free(p[r % 32]);
        p[r % 32] = get(size);
        for (size_t k = 0; k < size; k += 4096) ((char *)p[r % 32])[k] = 1;
    }
    for (int i = 0; i < 32; i++) free(p[i]);
    return 2 * n;
}

enum { THREADS = 4 };
static long per_thread;
static void *mixed_thread(void *arg) {
    mixed(per_thread);
    return arg;
}
static _Atomic(void *) box[1024];
static void *swap_thread(void *arg) {                      /* what one thread allocates, another frees */
    uint64_t s = (uint64_t)(uintptr_t)arg + 1;
    for (long i = 0; i < per_thread; i++) {
        uint64_t r = rnd(&s);
        free(atomic_exchange(&box[r % 1024], get(16 + (size_t)(r >> 32) % 500)));
    }
    return NULL;
}
static long threads(void *(*f)(void *), long n) {
    pthread_t t[THREADS];
    per_thread = n / THREADS;
    for (uintptr_t i = 0; i < THREADS; i++) if (pthread_create(&t[i], NULL, f, (void *)i)) abort();
    for (int i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
    return per_thread * THREADS * 2;
}

static long peak_resident(void) {
#ifdef __APPLE__
    struct rusage u;
    getrusage(RUSAGE_SELF, &u);
    return (long)u.ru_maxrss / 1024;
#else
    /* Not ru_maxrss: Linux carries that over from the process that started this one, and the figure was that of the Python script. */
    char line[256];
    long kib = 0;
    FILE *f = fopen("/proc/self/status", "r");
    while (f && fgets(line, sizeof line, f)) if (sscanf(line, "VmHWM: %ld", &kib) == 1) break;
    if (f) fclose(f);
    return kib;
#endif
}

int main(int argc, char **argv) {
    const char *w = argc > 1 ? argv[1] : "";
    double scale = argc > 2 ? atof(argv[2]) : 1, start = now();
    long ops;
    if (!strcmp(w, "pairs")) ops = pairs((long)(30e6 * scale));
    else if (!strcmp(w, "mixed")) ops = mixed((long)(8e6 * scale));
    else if (!strcmp(w, "trees")) ops = trees((long)(120 * scale) + 1);
    else if (!strcmp(w, "growing")) ops = growing((long)(400 * scale) + 1);
    else if (!strcmp(w, "large")) ops = large((long)(100e3 * scale));
    else if (!strcmp(w, "mixed-4t")) ops = threads(mixed_thread, (long)(24e6 * scale));
    else if (!strcmp(w, "handoff-4t")) ops = threads(swap_thread, (long)(12e6 * scale));
    else return fprintf(stderr, "bench pairs|mixed|trees|growing|large|mixed-4t|handoff-4t [scale]\n"), 2;
    double took = now() - start;
    printf("%.0f %ld\n", (double)ops / took, peak_resident());
    return 0;
}
