/* What malloc and its relatives promise, one promise at a time; and what must stop the program. */
#include "check.h"
#include "kmalloc.h"

#include <errno.h>

#define KB ((size_t)1024)
#define MB (KB * 1024)

static const size_t SIZES[] = {0, 1, 8, 15, 16, 17, 100, 128, 129, 1000, 4096, 5000, 16384, 32767, 32768, 32769, 65536, 100000, 1 << 20, (1 << 20) + 1, 3 << 20, 5000000, 20 << 20};
#define NSIZES (sizeof SIZES / sizeof *SIZES)

static int all_zero(const unsigned char *p, size_t n) { return n == 0 || (p[0] == 0 && memcmp(p, p + 1, n - 1) == 0); }

static void size_classes_round_up_and_waste_little(void) {
    size_t last = 0;
    for (size_t n = 0; n <= 32768; n++) {
        size_t c = km_size_class(n);
        CHECK(c >= n && c >= last && c % 16 == 0);
        if (n > 128) CHECK((c - n) * 5 <= c);           /* at most a fifth wasted */
        CHECK(km_size_class(c) == c);
        last = c;
    }
    CHECK(km_size_class(32769) == 0);
}

static void memory_is_aligned_big_enough_and_writable(void) {
    void *p[NSIZES];
    for (size_t i = 0; i < NSIZES; i++) {
        p[i] = km_malloc(SIZES[i]);
        CHECK(p[i] && (uintptr_t)p[i] % 16 == 0 && km_usable_size(p[i]) >= SIZES[i] && km_owns(p[i]));
        memset(p[i], (int)i + 1, km_usable_size(p[i]));
    }
    HEAP_OK();
    for (size_t i = 0; i < NSIZES; i++) {
        unsigned char *q = p[i];
        size_t n = km_usable_size(q);
        CHECK(q[0] == i + 1 && memcmp(q, q + 1, n - 1) == 0);
        km_free(q);
    }
    HEAP_OK();
}

static void malloc_of_zero_gives_distinct_pointers(void) {
    void *a = km_malloc(0), *b = km_malloc(0);
    CHECK(a && b && a != b);
    km_free(a);
    km_free(b);
    km_free(NULL);
}

static void calloc_is_zero_even_where_there_was_something(void) {
    for (size_t i = 1; i < NSIZES; i++)
        for (int round = 0; round < 3; round++) {
            unsigned char *p = km_malloc(SIZES[i]);
            CHECK(p);
            memset(p, 0xEE, SIZES[i]);
            km_free(p);
            if (round == 1) km_trim();
            p = km_calloc(1, SIZES[i]);
            CHECK(p && all_zero(p, SIZES[i]));
            km_free(p);
        }
    HEAP_OK();
}

static void impossible_sizes_fail_with_enomem(void) {
    volatile size_t huge = SIZE_MAX, half = SIZE_MAX / 2 + 2;
    errno = 0;
    CHECK(!km_malloc(huge) && errno == ENOMEM);
    errno = 0;
    CHECK(!km_malloc((size_t)PTRDIFF_MAX) && errno == ENOMEM);
    errno = 0;
    CHECK(!km_calloc(half, 2) && errno == ENOMEM);      /* the product is 4: it must not wrap */
    errno = 0;
    CHECK(!km_reallocarray(NULL, half, 2) && errno == ENOMEM);
    errno = 0;
    CHECK(!km_aligned_alloc(4096, huge) && errno == ENOMEM);
    errno = 0;
    CHECK(!km_aligned_alloc((size_t)1 << 62, 1) && errno == ENOMEM);
    for (size_t i = 1; i < NSIZES; i++) {
        unsigned char *p = km_malloc(SIZES[i]);
        memset(p, 0x3C, SIZES[i]);
        errno = 0;
        CHECK(!km_realloc(p, huge) && errno == ENOMEM);
        CHECK(p[0] == 0x3C && p[SIZES[i] - 1] == 0x3C);  /* the old block is still there */
        km_free(p);
    }
}

static void realloc_keeps_the_contents_through_every_size(void) {
    for (size_t i = 0; i < NSIZES; i++)
        for (size_t j = 1; j < NSIZES; j++) {
            size_t a = SIZES[i], b = SIZES[j], keep = a < b ? a : b;
            unsigned char *p = km_malloc(a);
            for (size_t k = 0; k < a; k += a > 100000 ? 997 : 1) p[k] = (unsigned char)(k * 7 + i);
            p = km_realloc(p, b);
            CHECK(p && km_usable_size(p) >= b);
            for (size_t k = 0; k < keep; k += a > 100000 ? 997 : 1)
                if (p[k] != (unsigned char)(k * 7 + i)) CHECK(!"contents lost");
            memset(p, 1, b);
            km_free(p);
        }
    HEAP_OK();
    unsigned char *q = km_realloc(NULL, 100);
    CHECK(q);
    q = km_realloc(q, 0);
#ifndef __APPLE__
    CHECK(!q);                                           /* like glibc: freed */
#else
    CHECK(q);
#endif
    km_free(q);
}

static void a_large_block_grows_and_shrinks_in_place(void) {
    unsigned char *p = km_malloc(200 * KB);
    memset(p, 0x77, 200 * KB);
    unsigned char *q = km_realloc(p, 600 * KB);          /* the pages behind it are free */
    CHECK(q == p && km_usable_size(q) >= 600 * KB);
    memset(q, 0x77, 600 * KB);
    HEAP_OK();
    q = km_realloc(p, 100 * KB);
    CHECK(q == p && km_usable_size(q) < 120 * KB);
    HEAP_OK();
    unsigned char *next = km_malloc(100 * KB);           /* the tail that was given back is used again */
    CHECK(next && km_stats().segments <= 2);
    km_free(next);
    km_free(q);
    HEAP_OK();
}

static void a_huge_block_grows_and_shrinks_without_losing_a_byte(void) {
    static const size_t STEPS[] = {2, 3, 9, 8, 30, 31, 5, 64, 2, 17};
    unsigned char *p = km_malloc(2 * MB);
    size_t size = 2 * MB;
    void *in_the_way[10];
    for (size_t k = 0; k < size; k += 1021) p[k] = (unsigned char)(k / 1021);
    for (int i = 0; i < 10; i++) {
        size_t to = STEPS[i] * MB + (size_t)i * 5000, keep = to < size ? to : size;
        p = km_realloc(p, to);
        CHECK(p && km_usable_size(p) >= to && km_stats().huge == 1 + (size_t)i);
        for (size_t k = 0; k < keep; k += 1021) if (p[k] != (unsigned char)(k / 1021)) CHECK(!"contents lost");
        for (size_t k = 0; k < to; k += 1021) p[k] = (unsigned char)(k / 1021);
        size = to;
        in_the_way[i] = km_malloc(2 * MB);               /* so that the next growth finds its way blocked, sometimes */
        CHECK(in_the_way[i]);
        HEAP_OK();
    }
    for (int i = 0; i < 10; i++) km_free(in_the_way[i]);
    km_free(p);
    CHECK(km_stats().huge == 0);
    HEAP_OK();
}

static void every_alignment_is_honoured(void) {
    for (size_t align = 1; align <= 16 * MB; align *= 2)
        for (size_t i = 0; i < NSIZES; i++) {
            void *p = km_aligned_alloc(align, SIZES[i]);
            CHECK(p && (uintptr_t)p % align == 0 && km_usable_size(p) >= SIZES[i] && km_owns(p));
            memset(p, 0x42, SIZES[i]);
            p = km_realloc(p, SIZES[i] + 1);             /* (realloc owes no alignment, only the contents) */
            CHECK(p && (SIZES[i] == 0 || *(unsigned char *)p == 0x42));
            km_free(p);
        }
    HEAP_OK();
    void *p = (void *)1;
    errno = 77;
    CHECK(km_posix_memalign(&p, 3, 8) == EINVAL && km_posix_memalign(&p, 4, 8) == EINVAL && km_posix_memalign(&p, 0, 8) == EINVAL);
    CHECK(km_posix_memalign(&p, 64, SIZE_MAX) == ENOMEM && p == (void *)1 && errno == 77);
    CHECK(km_posix_memalign(&p, 64, 8) == 0 && (uintptr_t)p % 64 == 0);
    km_free(p);
    CHECK(!km_aligned_alloc(24, 8) && errno == EINVAL);
}

static void free_leaves_errno_alone(void) {
    for (size_t i = 0; i < NSIZES; i++) {
        void *p = km_malloc(SIZES[i]);
        errno = 1234;
        km_free(p);
        CHECK(errno == 1234);
    }
}

static void memory_goes_back_to_the_system(void) {
    km_thread_flush();
    size_t before = km_stats().mapped;
    enum { N = 400 };
    void *p[N];
    for (int i = 0; i < N; i++) p[i] = memset(km_malloc(500 * KB), 1, 500 * KB);
    CHECK(km_stats().mapped > before + 150 * MB);
    HEAP_OK();
    for (int i = 0; i < N; i += 2) km_free(p[i]);        /* every other one first: the holes must be joined when the others go */
    HEAP_OK();
    for (int i = 1; i < N; i += 2) km_free(p[i]);
    HEAP_OK();
    CHECK(km_stats().mapped <= before + 8 * MB);
    void *h = km_malloc(100 * MB);
    CHECK(km_stats().huge == 1);
    km_free(h);
    CHECK(km_stats().huge == 0 && km_stats().mapped <= before + 8 * MB);
    km_trim();
    CHECK(km_stats().pages_dirty == 0);
}

static void a_free_span_joined_to_a_used_one_is_not_taken_for_zero(void) {
    /* To align the block, untouched pages are left free in front of it.  When the block is freed they are joined, and the whole is no longer zero. */
    for (size_t align = MB; align >= 32 * KB; align /= 2) {       /* (the largest first: later rounds find the pages already used) */
        void *hold = km_malloc(40 * KB);
        unsigned char *p = km_aligned_alloc(align, 64 * KB);
        CHECK(hold && p);
        memset(p, 0xEE, 64 * KB);
        km_free(p);
        HEAP_OK();
        p = km_calloc(1, MB);
        CHECK(p && all_zero(p, MB));
        memset(p, 0xEE, MB);
        km_free(p);
        km_free(hold);
        HEAP_OK();
    }
}

static void a_loop_does_not_grow_the_heap(void) {
    void *ring[64] = {0};
    size_t after_warmup = 0;
    for (int i = 0; i < 300000; i++) {
        km_free(ring[i % 64]);
        ring[i % 64] = km_malloc((size_t)(i * 37) % 9000);
        if (i == 20000) after_warmup = km_stats().peak_mapped;
    }
    CHECK(km_stats().peak_mapped == after_warmup);
    for (int i = 0; i < 64; i++) km_free(ring[i]);
    HEAP_OK();
}

/* ------------------------------------------------------------------------------------------------------------------------------ mistakes */

static char *volatile keep;                              /* (so that the compiler does not see through what follows) */

static void double_free_small(void) { keep = km_malloc(40), km_free(keep), km_free(keep); }
static void double_free_after_others(void) {
    char *a = keep = km_malloc(40);
    void *b = km_malloc(40), *c = km_malloc(40);
    km_free(a), km_free(b), km_free(c), km_free(keep);
}
static void double_free_through_the_central_list(void) {
    keep = km_malloc(40);
    km_free(keep);
    km_thread_flush();                                   /* it is no longer in this thread's cache */
    void *other = km_malloc(4000);                       /* (keeps its segment alive) */
    (void)other;
    km_free(keep);
}
static void double_free_large(void) { keep = km_malloc(100 * KB), km_free(keep), km_free(keep); }
static void double_free_huge(void) { keep = km_malloc(5 * MB), km_free(keep), km_free(keep); }
static void free_of_a_stack_address(void) {
    char on_stack[64];
    keep = on_stack;
    km_free(keep);
}
static void free_of_the_middle_of_an_object(void) { keep = km_malloc(100), km_free(keep + 16); }
static void free_of_the_middle_of_a_large_block(void) { keep = km_malloc(100 * KB), km_free(keep + 16384); }
static void free_of_the_middle_of_a_huge_block(void) { keep = km_malloc(9 * MB), km_free(keep + 5 * MB); }
static void free_of_an_address_nobody_has(void) { km_free((void *)0x10), (void)0; }
static void realloc_of_a_freed_object(void) {
    keep = km_malloc(40);
    km_free(keep);
    keep = km_realloc(keep, 50);
}
static void write_after_free(void) {
    keep = km_malloc(40);
    km_free(keep);
    memset(keep, 'x', 40);
    keep = km_malloc(40);
}
static void overflow_into_a_free_neighbour(void) {
    char *p[8];
    for (int i = 0; i < 8; i++) p[i] = km_malloc(48);
    char *lowest = p[0];
    for (int i = 1; i < 8; i++) if (p[i] < lowest) lowest = p[i];
    km_free(lowest + 48);                                /* its right-hand neighbour, which is one of the eight */
    keep = lowest;
    memset(keep, 'x', 48 + 16);                          /* sixteen bytes too many */
    keep = km_malloc(48);
}

int main(void) {
    RUN(a_free_span_joined_to_a_used_one_is_not_taken_for_zero);     /* (first, while there is memory nobody has touched) */
    RUN(size_classes_round_up_and_waste_little);
    RUN(memory_is_aligned_big_enough_and_writable);
    RUN(malloc_of_zero_gives_distinct_pointers);
    RUN(calloc_is_zero_even_where_there_was_something);
    RUN(impossible_sizes_fail_with_enomem);
    RUN(realloc_keeps_the_contents_through_every_size);
    RUN(a_large_block_grows_and_shrinks_in_place);
    RUN(a_huge_block_grows_and_shrinks_without_losing_a_byte);
    RUN(every_alignment_is_honoured);
    RUN(free_leaves_errno_alone);
    RUN(memory_goes_back_to_the_system);
    RUN(a_loop_does_not_grow_the_heap);
    MUST_ABORT(double_free_small, "double free");
    MUST_ABORT(double_free_after_others, "double free");
    MUST_ABORT(double_free_through_the_central_list, "double free");
    MUST_ABORT(double_free_large, "double free");
    MUST_ABORT(double_free_huge, "double free");
    MUST_ABORT(free_of_a_stack_address, "invalid pointer");
    MUST_ABORT(free_of_the_middle_of_an_object, "invalid pointer");
    MUST_ABORT(free_of_the_middle_of_a_large_block, "invalid pointer");
    MUST_ABORT(free_of_the_middle_of_a_huge_block, "invalid pointer");
    MUST_ABORT(free_of_an_address_nobody_has, "invalid pointer");
    MUST_ABORT(realloc_of_a_freed_object, "freed pointer");
    MUST_ABORT(write_after_free, "overwritten");
    MUST_ABORT(overflow_into_a_free_neighbour, "overwritten");
    printf("test_api: all passed\n");
    return 0;
}
