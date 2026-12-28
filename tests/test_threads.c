/* Threads that come and go, objects freed by strangers, allocation while a thread is dying, and fork in the middle of it all. */
#include "check.h"
#include "kmalloc.h"

#include <pthread.h>
#include <stdatomic.h>

#if defined(__SANITIZE_THREAD__)
#define TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define TSAN 1
#endif
#endif

enum { ROUNDS = 150, WIDTH = 4, OBJECTS = 300 };
static void *left_behind[WIDTH][OBJECTS];

static void *leaves_objects_behind(void *arg) {
    void **mine = arg;
    for (int i = 0; i < OBJECTS; i++) {
        mine[i] = km_malloc((size_t)(i * 13) % 3000);
        CHECK(mine[i]);
        memset(mine[i], 0x5C, (size_t)(i * 13) % 3000);
    }
    return NULL;
}

static void threads_that_end_leave_nothing_but_what_they_did_not_free(void) {
    size_t peak = 0;
    for (int round = 0; round < ROUNDS; round++) {
        pthread_t t[WIDTH];
        for (int i = 0; i < WIDTH; i++) CHECK(pthread_create(&t[i], NULL, leaves_objects_behind, left_behind[i]) == 0);
        for (int i = 0; i < WIDTH; i++) pthread_join(t[i], NULL);
        for (int i = 0; i < WIDTH; i++)
            for (int k = 0; k < OBJECTS; k++) km_free(left_behind[i][k]);
        if (round == ROUNDS / 3) peak = km_stats().peak_mapped;
    }
    CHECK(km_stats().threads <= 1);                        /* the caches of 600 dead threads were given back */
    CHECK(km_stats().peak_mapped <= peak + ((size_t)4 << 20));
    HEAP_OK();
}

static void *allocates_once(void *arg) {
    km_free(km_malloc(100));
    return arg;
}
static void the_cache_of_a_dead_thread_is_used_again(void) {
    size_t before = 0;
    for (int i = 0; i < 400; i++) {
        pthread_t t;
        CHECK(pthread_create(&t, NULL, allocates_once, NULL) == 0);
        pthread_join(t, NULL);
        if (i == 5) before = km_stats().mapped;
    }
    CHECK(km_stats().mapped == before);                    /* not one page more for 394 more threads */
}

static pthread_key_t late_key;
static atomic_int late_calls;
static void allocates_while_dying(void *arg) {
    for (int i = 0; i < 200; i++) {
        void *p = km_malloc((size_t)i * 50);
        CHECK(p);
        memset(p, 1, (size_t)i * 50);
        km_free(p);
    }
    km_free(arg);
    if (atomic_fetch_add(&late_calls, 1) % 3) pthread_setspecific(late_key, km_malloc(32));     /* and asks to be called again */
}
static void *has_a_destructor(void *arg) {
    pthread_setspecific(late_key, km_malloc(32));
    return arg;
}
static void destructors_may_still_allocate(void) {
    CHECK(pthread_key_create(&late_key, allocates_while_dying) == 0);
    for (int i = 0; i < 60; i++) {
        pthread_t t;
        CHECK(pthread_create(&t, NULL, has_a_destructor, NULL) == 0);
        pthread_join(t, NULL);
    }
    CHECK(late_calls >= 60 && km_stats().threads <= 1);
    HEAP_OK();
}

#ifndef TSAN                                                /* (ThreadSanitizer does not support fork in a program with threads) */
static atomic_bool stop;
static void *hammer(void *arg) {
    unsigned x = (unsigned)(uintptr_t)arg;
    void *p[32] = {0};
    while (!atomic_load(&stop)) {
        x = x * 1664525u + 1013904223u;
        unsigned i = x >> 27;
        km_free(p[i]);
        p[i] = km_malloc((x >> 8) % ((x >> 24) % 16 ? 2000 : 200000));
    }
    for (int i = 0; i < 32; i++) km_free(p[i]);
    return NULL;
}
static void a_child_forked_amid_the_traffic_can_allocate(void) {
    pthread_t t[3];
    for (uintptr_t i = 0; i < 3; i++) CHECK(pthread_create(&t[i], NULL, hammer, (void *)(i + 1)) == 0);
    for (int i = 0; i < 40; i++) {
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            alarm(20);                                      /* if a lock was left held, the child would wait for it forever */
            for (int k = 0; k < 500; k++) {
                char *p = km_malloc((size_t)(k * 700) % 150000 + 1);
                if (!p) _exit(2);
                p[0] = 1;
                km_free(p);
            }
            _exit(km_check() ? 3 : 0);
        }
        int status;
        CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    atomic_store(&stop, true);
    for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
    HEAP_OK();
}
#endif

int main(void) {
    RUN(threads_that_end_leave_nothing_but_what_they_did_not_free);
    RUN(the_cache_of_a_dead_thread_is_used_again);
    RUN(destructors_may_still_allocate);
#ifndef TSAN
    RUN(a_child_forked_amid_the_traffic_can_allocate);
#endif
    printf("test_threads: all passed\n");
    return 0;
}
