/* kmalloc: a general-purpose memory allocator written from scratch.
 *
 * Memory comes from the operating system in 4 MiB SEGMENTS, aligned to 4 MiB, so that masking any pointer finds the head of its segment.  A segment
 * is 256 PAGES of 16 KiB; the first few hold the segment's header, which has a descriptor for every page.  Runs of pages (SPANS) are cut from
 * segments and joined with their free neighbours when they come back.  Three kinds of request:
 *
 *   small  (up to 32 KiB)  rounded up to one of 40 size classes.  A span is cut into objects of one class (a SLAB).
 *   large  (up to 1 MiB)   a span of its own.
 *   huge   (above that)    a mapping of its own from the operating system.
 *
 * Threads: every thread keeps a small CACHE of free objects per class and serves itself from it without a lock.  When the cache is empty or full, a batch
 * of objects moves between it and the CENTRAL lists, one lock per class.  Spans are managed under one more lock.  Lock order: class, then heap.
 *
 * All bookkeeping lives in the segment headers, away from the user's data, except in objects that are free: those hold the link to the next free
 * object, scrambled with a secret, and a tag that only a free object has.  The tag is what catches a double free, and a write to freed memory.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "kmalloc.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#if defined(__APPLE__) || defined(__linux__)
#include <sys/random.h>
#endif

#define likely(x) __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#define NOINLINE __attribute__((noinline))

#define PAGE_SHIFT 14
#define PAGE ((size_t)1 << PAGE_SHIFT)
#define SEG_SHIFT 22
#define SEG ((size_t)1 << SEG_SHIFT)
#define SEG_PAGES ((unsigned)(SEG >> PAGE_SHIFT))
#define NUM_CLASSES 40
#define MAX_SMALL ((size_t)32768)
#define MAX_LARGE ((size_t)1 << 20)
#define MIN_ALIGN ((size_t)16)
#define ADDRESS_BITS 48
#define KEEP_FREE_SEGMENTS 1            /* wholly free segments kept, so that a program at the edge does not map and unmap forever */
#define MAX_DIRTY_PAGES 2048            /* 32 MiB of free but untouched-by-the-kernel memory, then it is given back */
#define CACHE_BYTES ((size_t)65536)     /* the most a thread keeps of one class, in bytes ... */
#define CACHE_MAX 256                   /* ... and in objects */

enum { ST_FREE = 0, ST_HEADER, ST_SLAB, ST_LARGE };

/* A free object.  Every object is at least 16 bytes, so this always fits. */
typedef struct object {
    uintptr_t link;                     /* the next free object, scrambled */
    uintptr_t tag;                      /* proof of being free: secret ^ address */
} object_t;

/* One per page.  The descriptor of a span's first page describes the span; those of the other pages only say where the first one is. */
typedef struct span {
    struct span *next, *prev;           /* in the list of free spans of this length, or of slabs of this class that have room */
    object_t *freelist;                 /* slab: objects that came back */
    uint32_t carved;                    /* slab: objects cut so far (the rest of the slab has never been touched) */
    uint32_t used;                      /* slab: objects handed out (to a thread cache or to the program) */
    uint32_t capacity;                  /* slab: how many objects fit */
    uint16_t npages;
    uint16_t first;                     /* index of the first page of the span this page belongs to */
    uint8_t state;
    uint8_t cls;
    uint8_t zeroed;                     /* free or large: the memory is known to be all zeros */
    uint8_t dirty;                      /* free: the memory has been written since the kernel gave it */
    uint8_t listed;                     /* slab: is in its class's list */
} span_t;

typedef struct segment {
    struct segment *next, *prev;
    size_t huge_size;                   /* bytes mapped, if this is the head of a huge allocation; 0 for an ordinary segment */
    size_t huge_offset;                 /* where the user's memory starts, from the head */
    span_t pages[SEG_PAGES];
} segment_t;

_Static_assert(sizeof(void *) == 8, "a 64-bit system is needed: the map of segments covers 48-bit addresses");
#define HEADER_PAGES ((unsigned)((sizeof(segment_t) + PAGE - 1) >> PAGE_SHIFT))
#define USABLE_PAGES (SEG_PAGES - HEADER_PAGES)

typedef struct {
    pthread_mutex_t lock;
    span_t *room;                       /* slabs of this class with at least one free object */
    uint32_t empty;                     /* how many of them have nothing handed out */
    char pad[64];
} central_t;

typedef struct {
    object_t *head;
    uint32_t count;
} bin_t;

typedef struct cache {
    bin_t bin[NUM_CLASSES];
    struct cache *next;                 /* in the list of unused cache structures */
} cache_t;

static struct {
    pthread_mutex_t lock;
    span_t free[SEG_PAGES];             /* list heads: free spans of exactly i pages */
    uint64_t nonempty[SEG_PAGES / 64];
    segment_t *segments;
    segment_t *huge;
    cache_t *unused_caches;
    char *meta, *meta_end;              /* memory for our own structures */
    size_t free_segments;
    size_t dirty_pages;
    km_stats_t stats;
} heap = {.lock = PTHREAD_MUTEX_INITIALIZER};

static central_t central[NUM_CLASSES];
static struct {
    uint32_t size, capacity, max_cached, batch;
    uint16_t npages;
    uint64_t inverse;                   /* 2^40 / size, rounded up: divides an offset by the size without a division */
} class_info[NUM_CLASSES];

static uintptr_t secret_link, secret_tag;
static size_t os_page;
static int opt_junk;
static atomic_int initialized;
static pthread_mutex_t init_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_key_t cache_key;

/* One bit per possible segment of the address space: 8 MiB of zero pages that are touched only where they are used. */
#define NUM_SEG_BITS ((size_t)1 << (ADDRESS_BITS - SEG_SHIFT))
static _Atomic uint64_t seg_known[NUM_SEG_BITS / 64];       /* a segment (or huge allocation) of ours starts here */
static _Atomic uint64_t seg_behind[NUM_SEG_BITS / 64];      /* user memory of a huge allocation starts here; its head is one segment lower */

static void print_stats_to(int fd);

/* ------------------------------------------------------------------------------------------------------------------------------ errors */

/* The heap is damaged or the program is wrong: say what and stop.  Nothing here may allocate. */
NOINLINE static _Noreturn void die(const char *what, const void *ptr) {
    char msg[160];
    size_t n = 0;
    for (const char *p = "kmalloc: "; *p; p++) msg[n++] = *p;
    for (const char *p = what; *p && n < 120; p++) msg[n++] = *p;
    for (const char *p = ": 0x"; *p; p++) msg[n++] = *p;
    for (int shift = 60; shift >= 0; shift -= 4) msg[n++] = "0123456789abcdef"[((uintptr_t)ptr >> shift) & 15];
    msg[n++] = '\n';
    ssize_t ignored = write(2, msg, n);
    (void)ignored;
    abort();
}

/* ------------------------------------------------------------------------------------------------------------------------------ size classes */

/* 16, 32, ... 128 in steps of 16, then four classes per doubling (160 192 224 256 320 ... 32768): at most a fifth of an object is wasted. */
static inline unsigned class_of(size_t n) {
    if (n <= 128) return n ? (unsigned)((n - 1) >> 4) : 0;
    unsigned lg = 63u - (unsigned)__builtin_clzll((unsigned long long)(n - 1));
    return 8 + (lg - 7) * 4 + (unsigned)(((n - 1) >> (lg - 2)) & 3);
}

static size_t class_size(unsigned c) { return c < 8 ? (size_t)(c + 1) << 4 : (size_t)((c - 8) % 4 + 5) << ((c - 8) / 4 + 5); }

size_t km_size_class(size_t n) { return n <= MAX_SMALL ? class_size(class_of(n)) : 0; }

static void init_classes(void) {
    for (unsigned c = 0; c < NUM_CLASSES; c++) {
        size_t size = class_size(c);
        unsigned pages = 1;                     /* the shortest slab that holds 8 objects and wastes at most 1/16 of itself */
        while ((pages << PAGE_SHIFT) < 8 * size || (pages << PAGE_SHIFT) % size > (pages << PAGE_SHIFT) / 16) pages++;
        size_t keep = CACHE_BYTES / size;
        class_info[c].size = (uint32_t)size;
        class_info[c].npages = (uint16_t)pages;
        class_info[c].capacity = (uint32_t)((pages << PAGE_SHIFT) / size);
        class_info[c].max_cached = (uint32_t)(keep < 4 ? 4 : keep > CACHE_MAX ? CACHE_MAX : keep);
        class_info[c].batch = class_info[c].max_cached / 2;
        class_info[c].inverse = (((uint64_t)1 << 40) + size - 1) / size;
        pthread_mutex_init(&central[c].lock, NULL);
    }
}

/* ------------------------------------------------------------------------------------------------------------------------------ the operating system */

static void *os_map(size_t size) {
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

/* A mapping of `size` bytes that starts `lead` bytes before a multiple of `align` (a power of two >= SEG).  Ask for just the size first: the kernel tends
 * to put mappings next to each other, so it is often aligned already; otherwise map too much and cut the ends off. */
static void *os_map_aligned(size_t size, size_t align, size_t lead) {
    char *p = os_map(size);
    if (!p) return NULL;
    if (((uintptr_t)p + lead) % align == 0) return p;
    munmap(p, size);
    if (size > SIZE_MAX - align) return NULL;
    p = os_map(size + align);
    if (!p) return NULL;
    size_t skip = (align - ((uintptr_t)p + lead) % align) % align;
    if (skip) munmap(p, skip);
    if (align - skip) munmap(p + skip + size, align - skip);
    return p + skip;
}

/* Tell the kernel that it may take the memory back.  Returns true if the memory is sure to read as zeros afterwards. */
static bool os_purge(void *p, size_t size) {
#if defined(__linux__)
    return madvise(p, size, MADV_DONTNEED) == 0;
#else
    madvise(p, size, MADV_FREE);
    return false;
#endif
}

/* ------------------------------------------------------------------------------------------------------------------------------ whose pointer is it? */

static inline void bit_set(_Atomic uint64_t *map, const void *p) {
    size_t i = (uintptr_t)p >> SEG_SHIFT;
    atomic_fetch_or_explicit(&map[i / 64], (uint64_t)1 << (i % 64), memory_order_release);
}
static inline void bit_clear(_Atomic uint64_t *map, const void *p) {
    size_t i = (uintptr_t)p >> SEG_SHIFT;
    atomic_fetch_and_explicit(&map[i / 64], ~((uint64_t)1 << (i % 64)), memory_order_release);
}
static inline bool bit_get(_Atomic uint64_t *map, const void *p) {
    size_t i = (uintptr_t)p >> SEG_SHIFT;
    return i < NUM_SEG_BITS && (atomic_load_explicit(&map[i / 64], memory_order_acquire) >> (i % 64) & 1);
}

/* The segment a pointer belongs to, or NULL if it is not ours. */
static inline segment_t *segment_of(const void *p) {
    segment_t *s = (segment_t *)((uintptr_t)p & ~(SEG - 1));
    if (likely(bit_get(seg_known, p))) return s;
    if (bit_get(seg_behind, p)) return (segment_t *)((char *)s - SEG);
    return NULL;
}

static inline segment_t *segment_of_span(const span_t *s) { return (segment_t *)((uintptr_t)s & ~(SEG - 1)); }
static inline unsigned index_of_span(const span_t *s) { return (unsigned)(s - segment_of_span(s)->pages); }
static inline char *span_start(const span_t *s) { return (char *)segment_of_span(s) + ((size_t)index_of_span(s) << PAGE_SHIFT); }

/* ------------------------------------------------------------------------------------------------------------------------------ spans (heap.lock held) */

static void list_add(span_t **head, span_t *s) {
    s->prev = NULL;
    s->next = *head;
    if (*head) (*head)->prev = s;
    *head = s;
}
static void list_remove(span_t **head, span_t *s) {
    if (s->prev) s->prev->next = s->next;
    else *head = s->next;
    if (s->next) s->next->prev = s->prev;
    s->next = s->prev = NULL;
}

static void free_list_add(span_t *s) {
    unsigned n = s->npages, i = index_of_span(s);
    segment_t *seg = segment_of_span(s);
    s->state = ST_FREE;
    s->first = (uint16_t)i;
    seg->pages[i + n - 1].first = (uint16_t)i;          /* so that the span after this one can find its beginning */
    list_add(&heap.free[n].next, s);
    heap.nonempty[n / 64] |= (uint64_t)1 << (n % 64);
    heap.stats.pages_free += n;
    if (s->dirty) heap.dirty_pages += n;
}

static void free_list_remove(span_t *s) {
    unsigned n = s->npages;
    list_remove(&heap.free[n].next, s);
    if (!heap.free[n].next) heap.nonempty[n / 64] &= ~((uint64_t)1 << (n % 64));
    heap.stats.pages_free -= n;
    if (s->dirty) heap.dirty_pages -= n;
}

static void account_map(size_t size) {
    heap.stats.mapped += size;
    if (heap.stats.mapped > heap.stats.peak_mapped) heap.stats.peak_mapped = heap.stats.mapped;
}

static bool add_segment(void) {
    segment_t *seg = os_map_aligned(SEG, SEG, 0);
    if (!seg) return false;
    account_map(SEG);
    heap.stats.segments++;
    heap.free_segments++;
    seg->next = heap.segments;
    if (seg->next) seg->next->prev = seg;
    heap.segments = seg;
    for (unsigned i = 0; i < HEADER_PAGES; i++) seg->pages[i].state = ST_HEADER;
    span_t *s = &seg->pages[HEADER_PAGES];
    s->npages = (uint16_t)USABLE_PAGES;
    s->zeroed = 1;
    free_list_add(s);
    bit_set(seg_known, seg);
    return true;
}

static void drop_segment(segment_t *seg) {
    bit_clear(seg_known, seg);
    if (seg->prev) seg->prev->next = seg->next;
    else heap.segments = seg->next;
    if (seg->next) seg->next->prev = seg->prev;
    heap.stats.segments--;
    heap.stats.mapped -= SEG;
    munmap(seg, SEG);
}

/* Cut `n` pages off the front of a span that is in no list; the rest goes to the free lists. */
static void split(span_t *s, unsigned n) {
    if (s->npages == n) return;
    span_t *rest = s + n;
    rest->npages = (uint16_t)(s->npages - n);
    rest->zeroed = s->zeroed;
    rest->dirty = s->dirty;
    s->npages = (uint16_t)n;
    free_list_add(rest);
}

static void claim(span_t *s, uint8_t state) {
    segment_t *seg = segment_of_span(s);
    unsigned first = index_of_span(s);
    s->state = state;
    for (unsigned i = first; i < first + s->npages; i++) seg->pages[i].first = (uint16_t)first;
    heap.stats.pages_used += s->npages;
}

/* A span of `n` pages whose first page index is a multiple of `align` pages: the smallest free span that will do, split. */
static span_t *span_alloc(unsigned n, unsigned align, uint8_t state) {
    unsigned want = n + align - 1;
    for (int attempt = 0; attempt < 2; attempt++) {
        for (unsigned w = want / 64; w < SEG_PAGES / 64; w++) {
            uint64_t bits = heap.nonempty[w];
            if (w == want / 64) bits &= ~(uint64_t)0 << (want % 64);
            if (!bits) continue;
            span_t *s = heap.free[w * 64 + (unsigned)__builtin_ctzll(bits)].next;
            free_list_remove(s);
            if (s->npages == USABLE_PAGES) heap.free_segments--;
            unsigned lead = (align - index_of_span(s) % align) % align;
            if (lead) {
                span_t *front = s;
                s = front + lead;
                s->npages = (uint16_t)(front->npages - lead);
                s->zeroed = front->zeroed;
                s->dirty = front->dirty;
                front->npages = (uint16_t)lead;
                free_list_add(front);
            }
            split(s, n);
            claim(s, state);
            return s;
        }
        if (!add_segment()) return NULL;
    }
    return NULL;
}

static void purge_all(void) {
    if (os_page > PAGE) return;                         /* (a kernel with 64 KiB pages: our pages are too small for it) */
    for (unsigned n = 1; n < SEG_PAGES; n++)
        for (span_t *s = heap.free[n].next; s; s = s->next)
            if (s->dirty) {
                s->zeroed = os_purge(span_start(s), (size_t)n << PAGE_SHIFT);
                s->dirty = 0;
            }
    heap.dirty_pages = 0;
}

/* Take a span back: join it with the free spans on both sides, and give whole free segments and too much dirty memory back to the system. */
static void span_free(span_t *s) {
    segment_t *seg = segment_of_span(s);
    unsigned i = index_of_span(s);
    heap.stats.pages_used -= s->npages;
    s->zeroed = 0;
    s->dirty = 1;
    s->state = ST_FREE;
    unsigned after = i + s->npages;
    if (after < SEG_PAGES && seg->pages[after].state == ST_FREE && seg->pages[after].first == after) {
        span_t *b = &seg->pages[after];
        free_list_remove(b);
        s->npages = (uint16_t)(s->npages + b->npages);
    }
    span_t *a = &seg->pages[seg->pages[i - 1].first];   /* (page i-1 exists: page 0 is the header) */
    if (a->state == ST_FREE && index_of_span(a) + a->npages == i) {
        free_list_remove(a);
        a->npages = (uint16_t)(a->npages + s->npages);
        a->zeroed = 0;
        a->dirty = 1;
        s = a;
    }
    if (s->npages == USABLE_PAGES) {
        if (heap.free_segments >= KEEP_FREE_SEGMENTS) {
            drop_segment(seg);
            return;
        }
        heap.free_segments++;
    }
    free_list_add(s);
    if (heap.dirty_pages > MAX_DIRTY_PAGES) purge_all();
}

/* ------------------------------------------------------------------------------------------------------------------------------ slabs (class lock held) */

static inline object_t *scramble(const object_t *at, uintptr_t link) { return (object_t *)(link ^ secret_link ^ ((uintptr_t)at >> 4)); }
static inline uintptr_t tag_for(const void *p) { return secret_tag ^ (uintptr_t)p; }

static inline void push(object_t **head, object_t *o) {
    o->link = (uintptr_t)scramble(o, (uintptr_t)*head);
    o->tag = tag_for(o);
    *head = o;
}

/* Take the first object of a list.  If its tag is damaged, somebody wrote to it after freeing it (or past the end of the object before it). */
static inline object_t *pop(object_t **head) {
    object_t *o = *head;
    if (unlikely(o->tag != tag_for(o))) die("a free object was overwritten (write after free, or overflow)", o);
    *head = scramble(o, o->link);
    o->tag = 0;
    return o;
}

/* Move up to `want` objects of class `c` onto `*list`.  Returns how many (0: out of memory). */
static unsigned central_take(unsigned c, object_t **list, unsigned want) {
    central_t *ct = &central[c];
    size_t size = class_info[c].size;
    unsigned got = 0;
    pthread_mutex_lock(&ct->lock);
    while (got < want) {
        span_t *s = ct->room;
        if (!s) {
            pthread_mutex_lock(&heap.lock);
            s = span_alloc(class_info[c].npages, 1, ST_SLAB);
            if (s) {
                s->cls = (uint8_t)c;
                s->freelist = NULL;
                s->carved = s->used = 0;
                s->capacity = class_info[c].capacity;
            }
            pthread_mutex_unlock(&heap.lock);
            if (!s) break;
            list_add(&ct->room, s);
            s->listed = 1;
            ct->empty++;
        }
        if (s->used == 0) ct->empty--;
        while (got < want && s->used < s->capacity) {
            object_t *o = s->freelist ? pop(&s->freelist) : (object_t *)(span_start(s) + size * s->carved++);
            push(list, o);
            s->used++;
            got++;
        }
        if (s->used == s->capacity) {
            list_remove(&ct->room, s);
            s->listed = 0;
        }
    }
    pthread_mutex_unlock(&ct->lock);
    return got;
}

/* Take `n` objects off `*list` and put them back into their slabs.  A slab with nothing handed out goes back to the heap, but one per class is kept. */
static void central_give(unsigned c, object_t **list, unsigned n) {
    central_t *ct = &central[c];
    pthread_mutex_lock(&ct->lock);
    while (n--) {
        object_t *o = pop(list);
        segment_t *seg = (segment_t *)((uintptr_t)o & ~(SEG - 1));
        span_t *s = &seg->pages[seg->pages[((uintptr_t)o & (SEG - 1)) >> PAGE_SHIFT].first];
        push(&s->freelist, o);
        s->used--;
        if (!s->listed) {
            list_add(&ct->room, s);
            s->listed = 1;
        }
        if (s->used == 0) {
            if (ct->empty >= 1) {
                list_remove(&ct->room, s);
                s->listed = 0;
                pthread_mutex_lock(&heap.lock);
                span_free(s);
                pthread_mutex_unlock(&heap.lock);
            } else {
                ct->empty++;
            }
        }
    }
    pthread_mutex_unlock(&ct->lock);
}

/* ------------------------------------------------------------------------------------------------------------------------------ thread caches */

#define CACHE_DEAD ((cache_t *)1)       /* the thread is ending and has given its cache back: go to the central lists directly */

/* Where a thread finds its cache.  On Linux a thread-local variable of the initial-exec model (reading it never allocates).  On macOS the first access to a
 * thread-local variable of a library calls malloc, which would be us, so there it is a pthread key. */
#if defined(__APPLE__)
static inline cache_t *cache_get(void) { return likely(atomic_load_explicit(&initialized, memory_order_acquire)) ? pthread_getspecific(cache_key) : NULL; }
static void cache_set(cache_t *t) { pthread_setspecific(cache_key, t); }
static void cache_set_dead(void) { pthread_setspecific(cache_key, CACHE_DEAD); }
#else
static __thread cache_t *this_cache __attribute__((tls_model("initial-exec")));
static inline cache_t *cache_get(void) { return this_cache; }
static void cache_set(cache_t *t) {
    this_cache = t;
    pthread_setspecific(cache_key, t);  /* (only so that cache_destroy is called when the thread ends) */
}
static void cache_set_dead(void) { this_cache = CACHE_DEAD; }
#endif

static void cache_flush(cache_t *t) {
    for (unsigned c = 0; c < NUM_CLASSES; c++)
        if (t->bin[c].count) {
            central_give(c, &t->bin[c].head, t->bin[c].count);
            t->bin[c].count = 0;
        }
}

static void cache_destroy(void *arg) {
    cache_t *t = arg;
    if (t != CACHE_DEAD) {
        cache_flush(t);
        pthread_mutex_lock(&heap.lock);
        t->next = heap.unused_caches;
        heap.unused_caches = t;
        heap.stats.threads--;
        pthread_mutex_unlock(&heap.lock);
    }
    cache_set_dead();                   /* other destructors may still allocate and free */
}

static void before_fork(void) {
    for (unsigned c = 0; c < NUM_CLASSES; c++) pthread_mutex_lock(&central[c].lock);
    pthread_mutex_lock(&heap.lock);
}
static void after_fork_parent(void) {
    pthread_mutex_unlock(&heap.lock);
    for (unsigned c = NUM_CLASSES; c-- > 0;) pthread_mutex_unlock(&central[c].lock);
}
static void after_fork_child(void) {
    pthread_mutex_init(&heap.lock, NULL);
    for (unsigned c = 0; c < NUM_CLASSES; c++) pthread_mutex_init(&central[c].lock, NULL);
}

static char stats_file[256];
static void print_stats_at_exit(void) {
    int fd = stats_file[0] ? open(stats_file, O_WRONLY | O_CREAT | O_APPEND, 0600) : 2;
    if (fd >= 0) print_stats_to(fd);
    if (fd > 2) close(fd);
}

NOINLINE static void initialize(void) {
    pthread_mutex_lock(&init_lock);
    if (atomic_load_explicit(&initialized, memory_order_relaxed)) {
        pthread_mutex_unlock(&init_lock);
        return;
    }
    os_page = (size_t)sysconf(_SC_PAGESIZE);
    uintptr_t seed[2] = {(uintptr_t)&heap ^ (uintptr_t)getpid() << 20, (uintptr_t)seed ^ (uintptr_t)&initialize};
    int saved = errno;
    if (getentropy(seed, sizeof seed) != 0) errno = saved;      /* (then the addresses above, which are randomised too, have to do) */
    secret_link = seed[0] & ~(uintptr_t)15;
    secret_tag = seed[1] | 1;                                   /* odd: a tag is never 0 and never a pointer */
    init_classes();
    pthread_key_create(&cache_key, cache_destroy);
    atomic_store_explicit(&initialized, 1, memory_order_release);
    pthread_mutex_unlock(&init_lock);
}

static inline void ensure_init(void) {
    if (unlikely(!atomic_load_explicit(&initialized, memory_order_acquire))) initialize();
}

/* What can wait until the C library is ready.  When this library is preloaded, the dynamic loader calls malloc before there is an environment to read, so
 * this is not part of initialize().  (pthread_atfork and atexit may themselves allocate.) */
__attribute__((constructor)) static void configure(void) {
    ensure_init();
    pthread_atfork(before_fork, after_fork_parent, after_fork_child);
    const char *v = getenv("KMALLOC_JUNK");
    opt_junk = v && *v == '1';
    v = getenv("KMALLOC_STATS");
    if (v && *v && strlen(v) < sizeof stats_file) {         /* "1": to standard error; anything else is the name of a file to add a line to */
        if (strcmp(v, "1") != 0) strcpy(stats_file, v);
        atexit(print_stats_at_exit);
    }
}

/* The calling thread has no cache yet: make one.  NULL if it is ending or there is no memory. */
NOINLINE static cache_t *cache_create(void) {
    ensure_init();
    if (cache_get() == CACHE_DEAD) return NULL;
    pthread_mutex_lock(&heap.lock);
    cache_t *t = heap.unused_caches;
    if (t) {
        heap.unused_caches = t->next;
    } else {
        if ((size_t)(heap.meta_end - heap.meta) < sizeof(cache_t)) {
            size_t size = sizeof(cache_t) * 64 > 65536 ? sizeof(cache_t) * 64 : 65536;
            size = (size + PAGE - 1) & ~(PAGE - 1);
            char *m = os_map(size);
            if (m) {
                heap.meta = m;
                heap.meta_end = m + size;
                account_map(size);
            }
        }
        if ((size_t)(heap.meta_end - heap.meta) >= sizeof(cache_t)) {
            t = (cache_t *)heap.meta;
            heap.meta += (sizeof(cache_t) + 63) & ~(size_t)63;
            if (heap.meta > heap.meta_end) heap.meta = heap.meta_end;
        }
    }
    if (t) heap.stats.threads++;
    pthread_mutex_unlock(&heap.lock);
    if (t) {
        memset(t, 0, sizeof *t);
        cache_set(t);
    }
    return t;
}

/* ------------------------------------------------------------------------------------------------------------------------------ small objects */

NOINLINE static void *small_alloc_slow(unsigned c) {
    cache_t *t = cache_get();
    if (!t || t == CACHE_DEAD) t = cache_create();
    object_t *list = NULL;
    if (!t) return central_take(c, &list, 1) ? (void *)pop(&list) : NULL;
    bin_t *b = &t->bin[c];
    if (!b->head) {
        unsigned got = central_take(c, &b->head, class_info[c].batch);
        if (!got) return NULL;
        b->count = got;
    }
    b->count--;
    return pop(&b->head);
}

static inline void *small_alloc(unsigned c) {
    cache_t *t = cache_get();
    if (likely((uintptr_t)t > 1)) {
        bin_t *b = &t->bin[c];
        if (likely(b->head != NULL)) {
            b->count--;
            return pop(&b->head);
        }
    }
    return small_alloc_slow(c);
}

NOINLINE static void small_free_slow(object_t *o, unsigned c) {
    cache_t *t = cache_get();
    if (!t || t == CACHE_DEAD) t = cache_create();
    if (!t) {
        object_t *list = NULL;
        push(&list, o);
        central_give(c, &list, 1);
        return;
    }
    bin_t *b = &t->bin[c];
    if (b->count >= class_info[c].max_cached) {
        central_give(c, &b->head, class_info[c].batch);
        b->count -= class_info[c].batch;
    }
    push(&b->head, o);
    b->count++;
}

static inline void small_free(void *p, unsigned c) {
    object_t *o = p;
    if (unlikely(o->tag == tag_for(o))) die("double free", p);
    cache_t *t = cache_get();
    if (likely((uintptr_t)t > 1)) {
        bin_t *b = &t->bin[c];
        if (likely(b->count < class_info[c].max_cached)) {
            push(&b->head, o);
            b->count++;
            return;
        }
    }
    small_free_slow(o, c);
}

/* ------------------------------------------------------------------------------------------------------------------------------ large and huge */

static void *large_alloc(size_t size, size_t align, bool *zeroed) {
    unsigned n = (unsigned)((size + PAGE - 1) >> PAGE_SHIFT);
    unsigned a = align > PAGE ? (unsigned)(align >> PAGE_SHIFT) : 1;
    pthread_mutex_lock(&heap.lock);
    span_t *s = span_alloc(n, a, ST_LARGE);
    if (s) *zeroed = s->zeroed;
    pthread_mutex_unlock(&heap.lock);
    return s ? span_start(s) : NULL;
}

static inline size_t round_os(size_t n) { return (n + os_page - 1) & ~(os_page - 1); }

static void huge_link(segment_t *h) {
    h->prev = NULL;
    h->next = heap.huge;
    if (h->next) h->next->prev = h;
    heap.huge = h;
}
static void huge_unlink(segment_t *h) {
    if (h->prev) h->prev->next = h->next;
    else heap.huge = h->next;
    if (h->next) h->next->prev = h->prev;
}

static void *huge_alloc(size_t size, size_t align) {
    /* The head is at a multiple of 4 MiB.  The user's memory starts one page later, or at the alignment asked for; if that is 4 MiB or more, exactly one
     * segment later, and seg_behind says so. */
    size_t offset = align >= SEG ? SEG : align > PAGE ? align : PAGE;
    if (size > PTRDIFF_MAX - offset - os_page) return NULL;
    size_t total = round_os(offset + size);
    segment_t *h = align > SEG ? os_map_aligned(total, align, SEG) : os_map_aligned(total, SEG, 0);
    if (!h) return NULL;
    h->huge_size = total;
    h->huge_offset = offset;
    pthread_mutex_lock(&heap.lock);
    huge_link(h);
    account_map(total);
    heap.stats.huge++;
    pthread_mutex_unlock(&heap.lock);
    bit_set(seg_known, h);
    if (offset == SEG) bit_set(seg_behind, (char *)h + SEG);
    return (char *)h + offset;
}

static void huge_free(segment_t *h) {
    size_t total = h->huge_size;
    bit_clear(seg_known, h);
    if (h->huge_offset == SEG) bit_clear(seg_behind, (char *)h + SEG);
    pthread_mutex_lock(&heap.lock);
    huge_unlink(h);
    heap.stats.mapped -= total;
    heap.stats.huge--;
    pthread_mutex_unlock(&heap.lock);
    munmap(h, total);
}

/* Change the size of a huge allocation without copying: cut the end off, map more behind it, or (Linux) let the kernel move the pages.  NULL if that cannot be done. */
static void *huge_resize(segment_t *h, size_t size) {
    size_t old = h->huge_size, offset = h->huge_offset;
    if (size > PTRDIFF_MAX - offset - os_page) return NULL;
    size_t total = round_os(offset + size);
    if (total == old) return (char *)h + offset;
    if (total < old) {
        munmap((char *)h + total, old - total);
        h->huge_size = total;
        pthread_mutex_lock(&heap.lock);
        heap.stats.mapped -= old - total;
        pthread_mutex_unlock(&heap.lock);
        return (char *)h + offset;
    }
#if defined(__linux__)
    if (mremap(h, old, total, 0) != MAP_FAILED) {               /* there was room behind it */
        h->huge_size = total;
        pthread_mutex_lock(&heap.lock);
        account_map(total - old);
        pthread_mutex_unlock(&heap.lock);
        return (char *)h + offset;
    }
    if (offset == SEG) return NULL;
    char *to = os_map_aligned(total, SEG, 0);
    if (!to) return NULL;
    bit_clear(seg_known, h);
    pthread_mutex_lock(&heap.lock);                             /* (the neighbours in the list point at it) */
    huge_unlink(h);
    segment_t *moved = mremap(h, old, total, MREMAP_MAYMOVE | MREMAP_FIXED, to);
    if (moved == MAP_FAILED) {
        huge_link(h);
        pthread_mutex_unlock(&heap.lock);
        bit_set(seg_known, h);
        return NULL;                                            /* (`to` is not unmapped: the kernel may have done it, and another thread may be there by now) */
    }
    moved->huge_size = total;
    huge_link(moved);
    account_map(total - old);
    pthread_mutex_unlock(&heap.lock);
    bit_set(seg_known, moved);
    return (char *)moved + offset;
#else
    /* Ask for the addresses right behind it.  Without MAP_FIXED this is a wish: if they are taken the kernel answers with others, and we decline. */
    char *end = (char *)h + old, *more = mmap(end, total - old, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (more == MAP_FAILED) return NULL;
    if (more != end) {
        munmap(more, total - old);
        return NULL;
    }
    h->huge_size = total;
    pthread_mutex_lock(&heap.lock);
    account_map(total - old);
    pthread_mutex_unlock(&heap.lock);
    return (char *)h + offset;
#endif
}

/* ------------------------------------------------------------------------------------------------------------------------------ finding what a pointer is */

typedef struct {
    segment_t *seg;
    span_t *span;                       /* NULL for a huge allocation */
} where_t;

/* What a pointer given to free or realloc is.  It must be exactly the start of an allocation: anything else ends the program. */
static inline where_t locate(const void *p, const char *complaint) {
    segment_t *seg = segment_of(p);
    if (unlikely(!seg)) die(complaint, p);
    if (unlikely(seg->huge_size)) {
        if ((const char *)p != (char *)seg + seg->huge_offset) die(complaint, p);
        return (where_t){seg, NULL};
    }
    size_t off = (uintptr_t)p & (SEG - 1);
    unsigned page = (unsigned)(off >> PAGE_SHIFT), first = seg->pages[page].first;
    span_t *s = &seg->pages[first];
    if (likely(s->state == ST_SLAB)) {
        size_t in = off - ((size_t)first << PAGE_SHIFT);
        uint64_t i = (in * class_info[s->cls].inverse) >> 40;
        if (likely(page - first < s->npages && i * class_info[s->cls].size == in && i < s->capacity)) return (where_t){seg, s};
    } else if (s->state == ST_LARGE && off == (size_t)first << PAGE_SHIFT) {
        return (where_t){seg, s};
    }
    die(complaint, p);
}

static inline size_t usable(where_t w) {
    if (!w.span) return w.seg->huge_size - w.seg->huge_offset;
    return w.span->state == ST_SLAB ? class_info[w.span->cls].size : (size_t)w.span->npages << PAGE_SHIFT;
}

/* ------------------------------------------------------------------------------------------------------------------------------ the interface */

static void *fail(void) {
    errno = ENOMEM;
    return NULL;
}

NOINLINE static void *big_alloc(size_t size, size_t align, bool *zeroed) {
    ensure_init();
    void *p;
    bool z = true;
    if (size <= MAX_LARGE && align <= MAX_LARGE) p = large_alloc(size, align, &z);
    else p = huge_alloc(size, align);
    if (!p) return fail();
    if (zeroed) *zeroed = z;
    else if (unlikely(opt_junk)) memset(p, 0xA5, size);
    return p;
}

void *km_malloc(size_t size) {
    if (likely(size <= MAX_SMALL)) {
        void *p = small_alloc(class_of(size));
        if (unlikely(!p)) return fail();
        if (unlikely(opt_junk)) memset(p, 0xA5, size);
        return p;
    }
    return big_alloc(size, 1, NULL);
}

void *km_calloc(size_t count, size_t size) {
    size_t total;
    if (unlikely(__builtin_mul_overflow(count, size, &total))) return fail();
    if (likely(total <= MAX_SMALL)) {
        void *p = small_alloc(class_of(total));
        if (unlikely(!p)) return fail();
        return memset(p, 0, total);
    }
    bool zeroed = false;
    void *p = big_alloc(total, 1, &zeroed);
    if (p && !zeroed) memset(p, 0, total);              /* memory fresh from the kernel is zero already */
    return p;
}

void km_free(void *p) {
    if (unlikely(!p)) return;
    where_t w = locate(p, "free of an invalid pointer (or a double free)");
    if (likely(w.span && w.span->state == ST_SLAB)) {
        if (unlikely(opt_junk) && ((object_t *)p)->tag != tag_for(p)) memset(p, 0x5A, class_info[w.span->cls].size);
        small_free(p, w.span->cls);
        return;
    }
    int saved = errno;                                  /* free must not change errno, and munmap may */
    if (w.span) {
        pthread_mutex_lock(&heap.lock);
        span_free(w.span);
        pthread_mutex_unlock(&heap.lock);
    } else {
        huge_free(w.seg);
    }
    errno = saved;
}

/* Large to large: give the tail back, or take pages from the free span behind. */
static bool large_resize(span_t *s, size_t size) {
    unsigned n = (unsigned)((size + PAGE - 1) >> PAGE_SHIFT);
    segment_t *seg = segment_of_span(s);
    unsigned i = index_of_span(s);
    bool ok = true;
    pthread_mutex_lock(&heap.lock);
    if (n < s->npages) {
        span_t *tail = s + n;
        tail->npages = (uint16_t)(s->npages - n);
        s->npages = (uint16_t)n;
        for (unsigned k = i + n; k < i + n + tail->npages; k++) seg->pages[k].first = (uint16_t)(i + n);
        span_free(tail);
    } else if (n > s->npages) {
        unsigned after = i + s->npages, need = n - s->npages;
        span_t *b = after < SEG_PAGES ? &seg->pages[after] : NULL;
        if (b && b->state == ST_FREE && b->first == after && b->npages >= need) {
            free_list_remove(b);
            split(b, need);
            heap.stats.pages_used += need;
            for (unsigned k = after; k < i + n; k++) seg->pages[k].first = (uint16_t)i;
            b->state = ST_LARGE;
            s->npages = (uint16_t)n;
        } else {
            ok = false;
        }
    }
    pthread_mutex_unlock(&heap.lock);
    return ok;
}

void *km_realloc(void *p, size_t size) {
    if (!p) return km_malloc(size);
#if !defined(__APPLE__)
    if (size == 0) {                                    /* what glibc does; on macOS it returns a minimum-sized object */
        km_free(p);
        return NULL;
    }
#endif
    where_t w = locate(p, "realloc of an invalid pointer");
    size_t old = usable(w);
    if (w.span && w.span->state == ST_SLAB) {
        if (unlikely(((object_t *)p)->tag == tag_for(p))) die("realloc of a freed pointer", p);
        if (size <= old && (size > old / 2 || old <= 64)) return p;             /* it fits and does not waste much */
    } else if (w.span) {
        if (size > MAX_SMALL && size <= MAX_LARGE && large_resize(w.span, size)) return p;
    } else if (size > MAX_LARGE) {
        int saved = errno;
        void *q = huge_resize(w.seg, size);
        errno = saved;
        if (q) return q;
    }
    void *q = km_malloc(size);
    if (!q) return NULL;                                /* the old allocation is untouched */
    memcpy(q, p, size < old ? size : old);
    km_free(p);
    return q;
}

void *km_reallocarray(void *p, size_t count, size_t size) {
    size_t total;
    if (__builtin_mul_overflow(count, size, &total)) return fail();
    return km_realloc(p, total);
}

/* `align` is a power of two. */
static void *aligned(size_t align, size_t size) {
    if (align <= MIN_ALIGN) return km_malloc(size);
    if (align <= PAGE && size <= MAX_SMALL) {
        /* Objects sit at multiples of their size from a page boundary: a class whose size is a multiple of the alignment is aligned. */
        size_t want = (size + align - 1) & ~(align - 1);
        for (unsigned c = class_of(want ? want : align); c < NUM_CLASSES; c++)
            if (class_size(c) % align == 0) {
                void *p = small_alloc(c);
                if (!p) return fail();
                if (unlikely(opt_junk)) memset(p, 0xA5, size);
                return p;
            }
    }
    return big_alloc(size ? size : 1, align, NULL);
}

void *km_aligned_alloc(size_t align, size_t size) {
    if (align == 0 || (align & (align - 1))) {
        errno = EINVAL;
        return NULL;
    }
    return aligned(align, size);
}

int km_posix_memalign(void **out, size_t align, size_t size) {
    if (align < sizeof(void *) || (align & (align - 1))) return EINVAL;
    int saved = errno;
    void *p = aligned(align, size);
    errno = saved;                                      /* the error is the return value; errno is left alone */
    if (!p) return ENOMEM;
    *out = p;
    return 0;
}

size_t km_usable_size(const void *p) { return p ? usable(locate(p, "usable size of an invalid pointer")) : 0; }

bool km_owns(const void *p) { return segment_of(p) != NULL; }

/* ------------------------------------------------------------------------------------------------------------------------------ looking after it */

void km_thread_flush(void) {
    cache_t *t = cache_get();
    if (t && t != CACHE_DEAD) cache_flush(t);
}

void km_trim(void) {
    int saved = errno;
    km_thread_flush();
    ensure_init();
    pthread_mutex_lock(&heap.lock);
    purge_all();
    pthread_mutex_unlock(&heap.lock);
    errno = saved;
}

km_stats_t km_stats(void) {
    ensure_init();
    pthread_mutex_lock(&heap.lock);
    km_stats_t s = heap.stats;
    s.pages_dirty = heap.dirty_pages;
    pthread_mutex_unlock(&heap.lock);
    return s;
}

static void print_stats_to(int fd) {
    km_stats_t s = km_stats();
    char line[256];
    int n = snprintf(line, sizeof line, "kmalloc: %zu KiB mapped (peak %zu KiB), %zu segments, %zu huge, %zu pages used, %zu free (%zu dirty), %zu thread caches\n",
                     s.mapped / 1024, s.peak_mapped / 1024, s.segments, s.huge, s.pages_used, s.pages_free, s.pages_dirty, s.threads);
    ssize_t ignored = write(fd, line, n > 0 ? (size_t)n : 0);
    (void)ignored;
}

void km_print_stats(void) { print_stats_to(2); }

#define CHECK(cond, what) \
    do {                  \
        if (!(cond)) return what; \
    } while (0)

static const char *check_slab(span_t *s) {
    static unsigned char seen[(16 * 1024 * 16 / 16 + 7) / 8];           /* (all locks are held: one checker at a time) */
    size_t size = class_info[s->cls].size;
    memset(seen, 0, sizeof seen);
    CHECK(s->cls < NUM_CLASSES && s->npages == class_info[s->cls].npages && s->capacity == class_info[s->cls].capacity, "a slab does not match its class");
    CHECK(s->used <= s->carved && s->carved <= s->capacity, "a slab counts more objects than it has");
    CHECK(s->listed == (s->used < s->capacity), "a slab with room is not in its list, or a full one is");
    unsigned n = 0;
    for (object_t *o = s->freelist; o; o = scramble(o, o->link)) {
        size_t off = (size_t)((char *)o - span_start(s));
        CHECK((char *)o >= span_start(s) && off % size == 0 && off / size < s->carved, "a free object is not in its slab");
        CHECK(!(seen[off / size / 8] >> (off / size % 8) & 1), "a free object is twice in the list");
        seen[off / size / 8] |= (unsigned char)(1u << (off / size % 8));
        CHECK(o->tag == tag_for(o), "a free object has a damaged tag");
        n++;
    }
    CHECK(n == s->carved - s->used, "the free objects of a slab do not add up");
    return NULL;
}

static const char *check_locked(void) {
    size_t used = 0, nfree = 0, dirty = 0, segments = 0, whole = 0, huge = 0, listed_free = 0;
    for (segment_t *seg = heap.segments; seg; seg = seg->next) {
        segments++;
        CHECK(segment_of(seg) == seg && seg->huge_size == 0, "a segment is not registered");
        CHECK(!seg->next || seg->next->prev == seg, "the list of segments is broken");
        bool previous_free = false;
        for (unsigned i = 0; i < SEG_PAGES;) {
            span_t *s = &seg->pages[i];
            if (i < HEADER_PAGES) {
                CHECK(s->state == ST_HEADER, "a header page is not marked");
                i++;
                continue;
            }
            CHECK(s->npages >= 1 && i + s->npages <= SEG_PAGES, "a span runs out of its segment");
            CHECK(s->first == i && seg->pages[i + s->npages - 1].first == i, "a span does not know where it starts");
            if (s->state == ST_FREE) {
                CHECK(!previous_free, "two free spans side by side were not joined");
                nfree += s->npages;
                if (s->dirty) dirty += s->npages;
                if (s->npages == USABLE_PAGES) whole++;
                if (s->zeroed)
                    for (size_t k = 0; k < (size_t)s->npages << PAGE_SHIFT; k += 512) CHECK(span_start(s)[k] == 0, "a span said to be zero is not");
            } else {
                CHECK(s->state == ST_SLAB || s->state == ST_LARGE, "a span has no valid state");
                used += s->npages;
                for (unsigned k = i; k < i + s->npages; k++) CHECK(seg->pages[k].first == i, "a page of a span points elsewhere");
                if (s->state == ST_SLAB) {
                    const char *bad = check_slab(s);
                    if (bad) return bad;
                }
            }
            previous_free = s->state == ST_FREE;
            i += s->npages;
        }
    }
    for (unsigned n = 1; n < SEG_PAGES; n++) {
        CHECK(!heap.free[n].next == !(heap.nonempty[n / 64] >> (n % 64) & 1), "the index of the free lists is wrong");
        for (span_t *s = heap.free[n].next; s; s = s->next) {
            CHECK(s->state == ST_FREE && s->npages == n, "a span is in the wrong free list");
            listed_free += n;
        }
    }
    for (unsigned c = 0; c < NUM_CLASSES; c++) {
        unsigned empty = 0;
        for (span_t *s = central[c].room; s; s = s->next) {
            CHECK(s->state == ST_SLAB && s->cls == c && s->listed, "a slab is in the wrong list");
            if (s->used == 0) empty++;
        }
        CHECK(empty == central[c].empty && empty <= 1, "the count of empty slabs is wrong");
    }
    for (segment_t *h = heap.huge; h; h = h->next) {
        huge++;
        CHECK(h->huge_size && segment_of((char *)h + h->huge_offset) == h, "a huge allocation is not registered");
    }
    CHECK(listed_free == nfree, "a free span is in no list");
    CHECK(used == heap.stats.pages_used && nfree == heap.stats.pages_free && dirty == heap.dirty_pages, "the page counts are wrong");
    CHECK(segments == heap.stats.segments && whole == heap.free_segments && huge == heap.stats.huge, "the segment counts are wrong");
    return NULL;
}

const char *km_check(void) {
    ensure_init();
    cache_t *t = cache_get();
    if (t && t != CACHE_DEAD)
        for (unsigned c = 0; c < NUM_CLASSES; c++) {
            unsigned n = 0;
            for (object_t *o = t->bin[c].head; o; o = scramble(o, o->link)) {
                CHECK(o->tag == tag_for(o), "an object in the thread cache has a damaged tag");
                CHECK(++n <= t->bin[c].count, "a bin of the thread cache is longer than its count");
            }
            CHECK(n == t->bin[c].count, "a bin of the thread cache is shorter than its count");
        }
    before_fork();                      /* (takes every lock in order) */
    const char *bad = check_locked();
    after_fork_parent();
    return bad;
}

#ifdef KM_OVERRIDE
#include "override.inc"
#endif
