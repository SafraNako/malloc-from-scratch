/* kmalloc: a general-purpose memory allocator written from scratch.
 *
 * The km_* functions behave like the standard functions of the same name.  Link the static library to use them next to the system allocator, or
 * preload the shared library to replace malloc in an existing program (see the README). */
#ifndef KMALLOC_H
#define KMALLOC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void *km_malloc(size_t size);
void *km_calloc(size_t count, size_t size);
void *km_realloc(void *ptr, size_t size);
void *km_reallocarray(void *ptr, size_t count, size_t size);
void km_free(void *ptr);
void *km_aligned_alloc(size_t alignment, size_t size);
int km_posix_memalign(void **out, size_t alignment, size_t size);

/* How many bytes may really be used at ptr: at least what was asked for. */
size_t km_usable_size(const void *ptr);

/* Is ptr inside memory this allocator manages?  (True also for a pointer that has been freed.) */
bool km_owns(const void *ptr);

typedef struct km_stats {
    size_t mapped;         /* bytes held from the operating system now */
    size_t peak_mapped;    /* the most that was ever held */
    size_t segments;       /* 4 MiB segments held */
    size_t huge;           /* allocations that have a mapping of their own */
    size_t pages_used;     /* 16 KiB pages given to slabs and large allocations */
    size_t pages_free;     /* pages in segments that are free */
    size_t pages_dirty;    /* free pages whose memory has not been given back */
    size_t threads;        /* thread caches in existence */
} km_stats_t;

km_stats_t km_stats(void);
void km_print_stats(void);

/* Give the calling thread's cached objects back to the shared lists (it happens by itself when a thread ends). */
void km_thread_flush(void);

/* Return the memory of every free page to the operating system. */
void km_trim(void);

/* Walk the whole heap and check every invariant.  Returns NULL if all is well, else a description of the first thing found wrong.  Meant for tests:
 * it takes every lock, and it sees only the calling thread's cache. */
const char *km_check(void);

/* The size an allocation of this size is rounded up to (0 if it is too big to be a small object). */
size_t km_size_class(size_t size);

#ifdef __cplusplus
}
#endif
#endif
