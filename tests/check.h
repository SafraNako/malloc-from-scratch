/* A test harness in one page: CHECK, TEST, and tests that must end in an abort with a given message. */
#ifndef CHECK_H
#define CHECK_H
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int checks_done;

#define CHECK(cond)                                                              \
    do {                                                                         \
        __atomic_add_fetch(&checks_done, 1, __ATOMIC_RELAXED);                   \
        if (!(cond)) {                                                           \
            fprintf(stderr, "%s:%d: FAILED: %s\n", __FILE__, __LINE__, #cond);   \
            exit(1);                                                             \
        }                                                                        \
    } while (0)

/* The whole heap must be consistent. */
#define HEAP_OK()                                                                \
    do {                                                                         \
        const char *bad_ = km_check();                                           \
        if (bad_) fprintf(stderr, "km_check: %s\n", bad_);                       \
        CHECK(!bad_);                                                            \
    } while (0)

#define RUN(test)                                                                \
    do {                                                                         \
        int before_ = checks_done;                                               \
        test();                                                                  \
        printf("ok   %-58s %8d checks\n", #test, checks_done - before_);         \
        fflush(stdout);                                                          \
    } while (0)

/* Run `f` in a child process, which must be killed by SIGABRT after writing a message that contains `text`. */
static inline void must_abort(void (*f)(void), const char *name, const char *text) {
    int fd[2];
    char out[2048];
    size_t n = 0;
    ssize_t r;
    int status;
    fflush(stdout);
    CHECK(pipe(fd) == 0);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        signal(SIGABRT, SIG_DFL);
        dup2(fd[1], 2);
        close(fd[0]);
        f();
        _exit(0);
    }
    close(fd[1]);
    while (n < sizeof out - 1 && (r = read(fd[0], out + n, sizeof out - 1 - n)) > 0) n += (size_t)r;
    out[n] = 0;
    close(fd[0]);
    CHECK(waitpid(pid, &status, 0) == pid);
    if (!(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT && strstr(out, text))) {
        fprintf(stderr, "%s: wanted an abort with \"%s\", got status %#x and: %s\n", name, text, (unsigned)status, out);
        CHECK(!"the program should have been stopped");
    }
    printf("ok   stopped: %-49s %s", name, strstr(out, "kmalloc:") ? strstr(out, "kmalloc:") : "\n");
    fflush(stdout);
}
#define MUST_ABORT(f, text) must_abort(f, #f, text)
#endif
