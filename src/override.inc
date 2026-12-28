/* Taking the place of the system's malloc.  Included at the end of kmalloc.c when the shared library is built. */

#if defined(__linux__)

/* The dynamic loader binds every call in the program and its libraries to the first definition it finds: a preloaded library comes first.  These are the names
 * the glibc manual ("Replacing malloc") says a replacement has to define, and the ones C23 added. */
#define ALIAS(f) __attribute__((alias(#f), visibility("default"), used))
void *malloc(size_t) ALIAS(km_malloc);
void *calloc(size_t, size_t) ALIAS(km_calloc);
void *realloc(void *, size_t) ALIAS(km_realloc);
void *reallocarray(void *, size_t, size_t) ALIAS(km_reallocarray);
void free(void *) ALIAS(km_free);
void *aligned_alloc(size_t, size_t) ALIAS(km_aligned_alloc);
int posix_memalign(void **, size_t, size_t) ALIAS(km_posix_memalign);
size_t malloc_usable_size(void *p);
size_t malloc_usable_size(void *p) { return km_usable_size(p); }

void *memalign(size_t align, size_t size);
void *memalign(size_t align, size_t size) {
    size_t a = MIN_ALIGN;
    while (a < align && a <= SIZE_MAX / 2) a <<= 1;     /* glibc rounds an alignment that is not a power of two up */
    return aligned(a, size);
}
void *valloc(size_t size);
void *valloc(size_t size) {
    ensure_init();
    return aligned(os_page, size);
}
void *pvalloc(size_t size);
void *pvalloc(size_t size) {
    ensure_init();
    if (size > SIZE_MAX - os_page) return fail();
    return aligned(os_page, round_os(size ? size : 1));
}
void free_sized(void *p, size_t size);
void free_sized(void *p, size_t size) {
    (void)size;
    km_free(p);
}
void free_aligned_sized(void *p, size_t align, size_t size);
void free_aligned_sized(void *p, size_t align, size_t size) {
    (void)align;
    (void)size;
    km_free(p);
}

#elif defined(__APPLE__)

/* dyld replaces the calls listed in the __interpose section, in every image but this one: here `free` is still the system's.  System libraries have allocated
 * before we are loaded and also allocate from zones directly, so a pointer that is not ours is handed on. */
#include <malloc/malloc.h>

static void mac_free(void *p) {
    if (km_owns(p)) km_free(p);
    else free(p);
}
static void *mac_realloc(void *p, size_t n) { return p && !km_owns(p) ? realloc(p, n) : km_realloc(p, n); }
static void *mac_reallocf(void *p, size_t n) {
    void *q = mac_realloc(p, n);
    if (!q && n) mac_free(p);
    return q;
}
static size_t mac_size(const void *p) { return km_owns(p) ? km_usable_size(p) : malloc_size(p); }
static void *mac_valloc(size_t n) {
    ensure_init();
    return aligned(os_page, n);
}
static void mac_zone_free(malloc_zone_t *z, void *p) {
    if (km_owns(p)) km_free(p);
    else malloc_zone_free(z, p);
}
static void *mac_zone_realloc(malloc_zone_t *z, void *p, size_t n) { return km_owns(p) ? km_realloc(p, n) : malloc_zone_realloc(z, p, n); }

#define INTERPOSE(ours, theirs) \
    __attribute__((used, section("__DATA,__interpose"))) static const struct { const void *a, *b; } interpose_##theirs = {(const void *)ours, (const void *)theirs}
INTERPOSE(km_malloc, malloc);
INTERPOSE(km_calloc, calloc);
INTERPOSE(mac_realloc, realloc);
INTERPOSE(mac_reallocf, reallocf);
INTERPOSE(mac_free, free);
INTERPOSE(km_aligned_alloc, aligned_alloc);
INTERPOSE(km_posix_memalign, posix_memalign);
INTERPOSE(mac_valloc, valloc);
INTERPOSE(mac_size, malloc_size);
INTERPOSE(mac_zone_free, malloc_zone_free);
INTERPOSE(mac_zone_realloc, malloc_zone_realloc);

#endif
