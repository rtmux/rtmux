/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * syscall_testing — RTMux Kernel Call Conformance Test Suite
 *
 * Exercises kernel calls with both valid and invalid arguments, verifying
 * return values, errno, and side effects.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stddef.h>
#include <semaphore.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <spawn.h>
#include <time.h>
#include <sys/dispatch.h>
#include <sys/elf.h>
#include <sys/mallocstats.h>
#include <sys/mman.h>
#include <sys/rtmux-core.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* __KSYS_BAD, for the out-of-range system call probe. Same relative-include
 * convention user-ptr-negative.c uses.
 */
#include "../../internal/include/sys/calls.h"

#include "outcome.h"
#include "test.h"

struct test_suite {
    const char *name;
    void (*run)(void);
};

static const struct test_suite test_suites[] = {
#define TEST_SUITE(token) {.name = #token, .run = test_##token}
#define TEST_SUITE_NAMED(label, token) {.name = (label), .run = test_##token}
    TEST_SUITE(timers),
    TEST_SUITE(sync),
    TEST_SUITE_NAMED("prio-loan", prio_loan),
    TEST_SUITE_NAMED("tlb-flush", tlb_flush),
    TEST_SUITE(printf),
    TEST_SUITE(setjmp),
    TEST_SUITE(time),
    TEST_SUITE(strftime),
    TEST_SUITE(qsort),
    TEST_SUITE(getopt),
    TEST_SUITE(env),
    TEST_SUITE_NAMED("malloc-stats", malloc_stats),
    TEST_SUITE(signals),
    TEST_SUITE(notifications),
    TEST_SUITE(capgate),
    TEST_SUITE_NAMED("debug-lifetime", debug_lifetime),
    TEST_SUITE_NAMED("trace-negative", trace_negative),
    TEST_SUITE_NAMED("user-ptr-negative", user_ptr_negative),
    TEST_SUITE(vfs),
    TEST_SUITE(perm),
    TEST_SUITE(exec),
    TEST_SUITE_NAMED("exec-signal", exec_signal),
    TEST_SUITE_NAMED("posix-options", posix_options),
    TEST_SUITE(sysconf),
    TEST_SUITE(gauges),
    TEST_SUITE_NAMED("kill-busy", kill_busy),
    TEST_SUITE_NAMED("yield-steal", yield_steal),
    TEST_SUITE_NAMED("tty-owner", tty_owner),
#undef TEST_SUITE_NAMED
#undef TEST_SUITE
};

static volatile uintptr_t fault_addr_seed = 1U;

/* Print the summary and return the exit status; with require_run, a run in
 * which no case executed fails.
 */
static int finish(int require_run)
{
    tc_summary(&suite_counts);
    return tc_status(&suite_counts, require_run) ? EXIT_FAILURE : EXIT_SUCCESS;
}

/* An interrupt that reaches a thread on its way into interrupt_wait must end
 * that wait. inject names the point where the kernel posts it (inject.h); a
 * lost one shows as the 150 ms guard timeout. A second wait then has to time
 * out: the interrupt is consumed exactly once.
 */
static void intr_pending_case(const char *inject, const char *where)
{
    char pid[16], what[96];
    uint64_t ns = 150000000;
    int rc;

    snprintf(pid, sizeof pid, "%d", (int) getpid());
    rc = inject_run(inject, pid, NULL);
    if (!rc && __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_INTR, NULL, &ns,
                               NULL) >= 0)
        rc = interrupt_wait(0, NULL);
    else
        rc = -1;
    snprintf(what, sizeof what, "pending interrupt reaches the waiter %s", where);
    check(rc == 0, what, "interrupt wait or injection failed");
    rc = __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_INTR, NULL, &ns, NULL);
    if (rc >= 0) {
        errno = 0;
        rc = interrupt_wait(0, NULL);
        check(rc == -1 && errno == ETIMEDOUT,
              "pending interrupt consumed exactly once", "unexpected second wake");
    } else {
        test_fail("pending interrupt consumed exactly once", "cannot arm guard timer");
    }
}

struct intr_spin {
    atomic_int pinned, turns, stop, done;
};

static void *intr_spinner(void *arg)
{
    struct intr_spin *spin = arg;

    atomic_store(&spin->pinned, test_pin_mask(2U) == 0 ? 1 : -1);
    while (!atomic_load(&spin->stop)) {
        atomic_fetch_add(&spin->turns, 1);
        (void) sched_yield();
    }
    atomic_store(&spin->done, 1);
    return NULL;
}

#define FAULT_RECOVERY_CHECK(name, expr, detail) \
    check((expr), "fault-recovery " #name, (detail))

#define FAULT_RECOVERY_EVENT(event, severity, cause, action) \
    printf("fault-event event_id=%s severity=%s subject=self cause=%s " \
           "action=%s authority_delta=none\n", \
           (event), (severity), (cause), (action))

#define FAULT_RECOVERY_SPAWN_SIG(name, event, arg, signo)                  \
    do {                                                                   \
        char *name##_argv[] = {"syscall_testing", (char *) (arg), NULL};   \
        pid_t name##_pid;                                                  \
        int name##_status;                                                 \
        int name##_rc = posix_spawn(&name##_pid, "/bin/syscall_testing",   \
                                    NULL, NULL, name##_argv, NULL);        \
        if (name##_rc != EOK) {                                            \
            test_fail("fault-recovery " #name " spawn",                   \
                      strerror(name##_rc));                                \
        } else {                                                           \
            pid_t name##_got = waitpid(name##_pid, &name##_status, 0);    \
            int name##_ok = name##_got == name##_pid &&                    \
                            WIFSIGNALED(name##_status) &&                  \
                            WTERMSIG(name##_status) == (signo);            \
            FAULT_RECOVERY_CHECK(                                          \
                name, name##_ok,                                           \
                "faulting child must be reaped with the documented signal"); \
            if (name##_ok)                                                 \
                FAULT_RECOVERY_EVENT((event), "thread-fatal", arg,         \
                                     "reported-signal");                   \
            else if (name##_got == name##_pid)                             \
                printf("fault-recovery " #name ": wait status %#x\n",      \
                       (unsigned) name##_status);                          \
            else                                                           \
                printf("fault-recovery " #name ": waitpid: %s\n",          \
                       strerror(errno));                                   \
        }                                                                  \
    } while (0)

struct pthread_cancel_child_ctx {
    sem_t ready;
    sem_t release;
    sem_t block;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    pthread_t target;
};


static int join_must_be_canceled(pthread_t tid)
{
    void *ret = NULL;
    int rc = pthread_join(tid, &ret);

    return rc == EOK && ret == PTHREAD_CANCELED ? EXIT_SUCCESS : EXIT_FAILURE;
}

static void *cancel_testcancel_worker(void *arg)
{
    struct pthread_cancel_child_ctx *ctx = arg;

    sem_post(&ctx->ready);
    for (;;) {
        pthread_testcancel();
        (void) __sched_yield();
    }
    return NULL;
}

static void *cancel_disabled_worker(void *arg)
{
    struct pthread_cancel_child_ctx *ctx = arg;

    if (pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL) != EOK)
        return (void *) 1;
    sem_post(&ctx->ready);
    (void) sem_wait(&ctx->release);
    if (pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL) != EOK)
        return (void *) 2;
    return (void *) 3;
}

static void *cancel_async_worker(void *arg)
{
    struct pthread_cancel_child_ctx *ctx = arg;

    if (pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, NULL) != EOK)
        return (void *) 1;
    sem_post(&ctx->ready);
    for (;;)
        (void) __sched_yield();
    return NULL;
}

static void *cancel_sem_wait_worker(void *arg)
{
    struct pthread_cancel_child_ctx *ctx = arg;

    sem_post(&ctx->ready);
    (void) sem_wait(&ctx->block);
    return (void *) 1;
}

static void *cancel_cond_wait_worker(void *arg)
{
    struct pthread_cancel_child_ctx *ctx = arg;

    if (pthread_mutex_lock(&ctx->mutex) != EOK)
        return (void *) 1;
    sem_post(&ctx->ready);
    (void) pthread_cond_wait(&ctx->cond, &ctx->mutex);
    (void) pthread_mutex_unlock(&ctx->mutex);
    return (void *) 2;
}

static void *cancel_cond_timedwait_worker(void *arg)
{
    struct pthread_cancel_child_ctx *ctx = arg;
    struct timespec ts;

    if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
        return (void *) 1;
    ts.tv_sec += 30;
    if (pthread_mutex_lock(&ctx->mutex) != EOK)
        return (void *) 2;
    sem_post(&ctx->ready);
    (void) pthread_cond_timedwait(&ctx->cond, &ctx->mutex, &ts);
    (void) pthread_mutex_unlock(&ctx->mutex);
    return (void *) 3;
}

static void *cancel_nanosleep_worker(void *arg)
{
    struct pthread_cancel_child_ctx *ctx = arg;
    struct timespec ts = {
        .tv_sec = 30,
        .tv_nsec = 0,
    };

    sem_post(&ctx->ready);
    (void) nanosleep(&ts, NULL);
    return (void *) 1;
}

static void *cancel_join_target_worker(void *arg)
{
    struct timespec ts = {
        .tv_sec = 30,
        .tv_nsec = 0,
    };

    (void) arg;
    (void) nanosleep(&ts, NULL);
    return NULL;
}

static void *cancel_join_waiter_worker(void *arg)
{
    struct pthread_cancel_child_ctx *ctx = arg;

    sem_post(&ctx->ready);
    (void) pthread_join(ctx->target, NULL);
    return (void *) 1;
}

static int cancel_child_common(void *(*worker)(void *), bool post_release)
{
    struct pthread_cancel_child_ctx ctx;
    pthread_t tid;
    int rc;

    if (sem_init(&ctx.ready, 0, 0) != 0 ||
        sem_init(&ctx.release, 0, 0) != 0 ||
        sem_init(&ctx.block, 0, 0) != 0 ||
        pthread_mutex_init(&ctx.mutex, NULL) != EOK ||
        pthread_cond_init(&ctx.cond, NULL) != EOK)
        return EXIT_FAILURE;

    rc = pthread_create(&tid, NULL, worker, &ctx);
    if (rc != EOK)
        return EXIT_FAILURE;
    (void) sem_wait(&ctx.ready);
    (void) nanosleep(&(struct timespec){.tv_nsec = 100000000L}, NULL);
    if (pthread_cancel(tid) != EOK)
        return EXIT_FAILURE;
    if (post_release)
        (void) sem_post(&ctx.release);
    return join_must_be_canceled(tid);
}

static int pthread_cancel_join_child(void)
{
    struct pthread_cancel_child_ctx ctx;
    pthread_t waiter;

    if (sem_init(&ctx.ready, 0, 0) != 0)
        return EXIT_FAILURE;
    if (pthread_create(&ctx.target, NULL, cancel_join_target_worker, NULL) !=
        EOK)
        return EXIT_FAILURE;
    if (pthread_create(&waiter, NULL, cancel_join_waiter_worker, &ctx) != EOK)
        return EXIT_FAILURE;
    (void) sem_wait(&ctx.ready);
    (void) nanosleep(&(struct timespec){.tv_nsec = 100000000L}, NULL);
    if (pthread_cancel(waiter) != EOK)
        return EXIT_FAILURE;
    if (join_must_be_canceled(waiter) != EXIT_SUCCESS)
        return EXIT_FAILURE;
    (void) pthread_cancel(ctx.target);
    return join_must_be_canceled(ctx.target);
}

static int pthread_cancel_child(const char *name)
{
    if (!strcmp(name, "testcancel"))
        return cancel_child_common(cancel_testcancel_worker, false);
    if (!strcmp(name, "disabled-enable"))
        return cancel_child_common(cancel_disabled_worker, true);
    if (!strcmp(name, "async"))
        return cancel_child_common(cancel_async_worker, false);
    if (!strcmp(name, "sem-wait"))
        return cancel_child_common(cancel_sem_wait_worker, false);
    if (!strcmp(name, "cond-wait"))
        return cancel_child_common(cancel_cond_wait_worker, false);
    if (!strcmp(name, "cond-timedwait"))
        return cancel_child_common(cancel_cond_timedwait_worker, false);
    if (!strcmp(name, "nanosleep"))
        return cancel_child_common(cancel_nanosleep_worker, false);
    if (!strcmp(name, "join"))
        return pthread_cancel_join_child();
    return EXIT_FAILURE;
}

#define LOADER_PT_GNU_STACK 0x6474e551
#if defined(__aarch64__)
#define LOADER_PT_NOTE_SPARE 0x6474e552 /* PT_GNU_RELRO */
#else
#define LOADER_PT_NOTE_SPARE 0x70000003 /* PT_RISCV_ATTRIBUTES */
#endif

enum loader_mutation {
    LOADER_MUTATE_PHENTSIZE,
    LOADER_MUTATE_LOAD_SIZE,
    LOADER_MUTATE_LOAD_WX,
    LOADER_MUTATE_INTERP_DUP,     /* PT_GNU_STACK becomes a second PT_INTERP */
    LOADER_MUTATE_INTERP_UNTERM,  /* the PT_INTERP string loses its NUL */
    LOADER_MUTATE_INTERP_OUTSIDE, /* the PT_INTERP string starts past EOF */
};

enum { LOADER_EXPECTED_ENOEXEC = 42 };

/* Copy /bin/true to dst, followed by extra zero bytes. */
static int copy_loader_fixture_extra(const char *dst, size_t extra)
{
    int in = open("/bin/true", O_RDONLY);

    if (in == -1)
        return errno;
    struct stat st;
    if (fstat(in, &st) != 0) {
        int err = errno;

        (void) close(in);
        return err;
    }
    (void) unlink(dst);
    int out = open(dst, O_CREAT | O_TRUNC | O_RDWR, 0700);
    if (out == -1) {
        int err = errno;

        (void) close(in);
        return err;
    }
    size_t maplen = (size_t) st.st_size + extra;
    flock_t space = {
        .l_whence = SEEK_SET,
        .l_len = (off_t) maplen,
    };
    if (fcntl(out, F_ALLOCSP, &space) == -1) {
        int err = errno;

        (void) close(in);
        (void) close(out);
        return err;
    }
    char *map = mmap(NULL, maplen, PROT_READ | PROT_WRITE, MAP_SHARED, out, 0);
    if (map == MAP_FAILED) {
        int err = errno;

        (void) close(in);
        (void) close(out);
        return err;
    }
    size_t done = 0;
    while (done < (size_t) st.st_size) {
        ssize_t n = read(in, map + done, (size_t) st.st_size - done);

        if (n < 0) {
            int err = errno;

            (void) munmap(map, maplen);
            (void) close(in);
            (void) close(out);
            return err;
        }
        if (n == 0)
            break;
        done += (size_t) n;
    }
    if (done != (size_t) st.st_size) {
        (void) munmap(map, maplen);
        (void) close(in);
        (void) close(out);
        return EIO;
    }
    (void) munmap(map, maplen);
    (void) close(in);
    if (close(out) != 0)
        return errno;
    return EOK;
}

static int copy_loader_fixture(const char *dst)
{
    return copy_loader_fixture_extra(dst, 0);
}

static int find_loader_pt_load(int fd, Elf64_Ehdr *ehdr, Elf64_Phdr *phdr,
                               off_t *offp)
{
    if (lseek(fd, 0, SEEK_SET) == (off_t) -1)
        return errno;
    if (read(fd, ehdr, sizeof(*ehdr)) != (ssize_t) sizeof(*ehdr))
        return EIO;
    if (memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr->e_phentsize != sizeof(*phdr))
        return ENOEXEC;

    for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
        off_t off = (off_t) ehdr->e_phoff + (off_t) i * ehdr->e_phentsize;

        if (lseek(fd, off, SEEK_SET) == (off_t) -1)
            return errno;
        if (read(fd, phdr, sizeof(*phdr)) != (ssize_t) sizeof(*phdr))
            return EIO;
        if (phdr->p_type == PT_LOAD) {
            *offp = off;
            return EOK;
        }
    }
    return ENOEXEC;
}

/* The first program header of type in a mapped image, or NULL. */
static Elf64_Phdr *loader_map_phdr(char *map, const Elf64_Ehdr *ehdr, uint32_t type)
{
    for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
        Elf64_Phdr *ph = (Elf64_Phdr *) (void *) (map + ehdr->e_phoff + i * sizeof *ph);

        if (ph->p_type == type)
            return ph;
    }
    return NULL;
}

static int mutate_loader_fixture(const char *path, enum loader_mutation mutation)
{
    int fd = open(path, O_RDWR);

    if (fd == -1)
        return errno;
    Elf64_Ehdr ehdr;
    Elf64_Phdr phdr;
    off_t phoff = 0;
    int status = find_loader_pt_load(fd, &ehdr, &phdr, &phoff);
    if (status != EOK) {
        (void) close(fd);
        return status;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        status = errno;
        (void) close(fd);
        return status;
    }
    char *map = mmap(NULL, (size_t) st.st_size, PROT_READ | PROT_WRITE,
                     MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        status = errno;
        (void) close(fd);
        return status;
    }

    switch (mutation) {
    case LOADER_MUTATE_PHENTSIZE:
        ehdr.e_phentsize = 0;
        memcpy(map + offsetof(Elf64_Ehdr, e_phentsize), &ehdr.e_phentsize,
               sizeof(ehdr.e_phentsize));
        break;
    case LOADER_MUTATE_LOAD_SIZE:
        phdr.p_filesz = 1;
        phdr.p_memsz = 0;
        memcpy(map + (size_t) phoff, &phdr, sizeof(phdr));
        break;
    case LOADER_MUTATE_LOAD_WX:
        phdr.p_flags |= PF_R | PF_W | PF_X;
        memcpy(map + (size_t) phoff, &phdr, sizeof(phdr));
        break;
    case LOADER_MUTATE_INTERP_DUP:
    case LOADER_MUTATE_INTERP_UNTERM:
    case LOADER_MUTATE_INTERP_OUTSIDE: {
        Elf64_Phdr *interp = loader_map_phdr(map, &ehdr, PT_INTERP);
        Elf64_Phdr *spare = loader_map_phdr(map, &ehdr, LOADER_PT_GNU_STACK);

        if (!interp || interp->p_filesz < 2 || !spare) {
            status = ENOEXEC;
            break;
        }
        if (mutation == LOADER_MUTATE_INTERP_DUP)
            *spare = *interp;
        else if (mutation == LOADER_MUTATE_INTERP_UNTERM)
            interp->p_filesz--;
        else
            interp->p_offset = (Elf64_Off) st.st_size;
        break;
    }
    }

    (void) munmap(map, (size_t) st.st_size);
    if (close(fd) != 0 && status == EOK)
        status = errno;
    return status;
}

static void check_loader_rejects(const char *name,
                                 enum loader_mutation mutation)
{
    char path[64];

    (void) snprintf(path, sizeof(path), "/dev/shmem/%s", name);
    int status = copy_loader_fixture(path);
    if (status == EOK)
        status = mutate_loader_fixture(path, mutation);
    if (status != EOK) {
        test_fail(name, strerror(status));
        (void) unlink(path);
        return;
    }

    char *argv[] = {(char *) "bad-loader-image", NULL};
    pid_t pid;
    status = posix_spawn(&pid, path, NULL, NULL, argv, NULL);
    if (status == EOK) {
        int child_status;

        (void) waitpid(pid, &child_status, 0);
        test_fail(name, "malformed image executed");
    } else {
        check(status == ENOEXEC, name, "loader must reject malformed images");
    }
    (void) unlink(path);
}

/* Turn two program headers roottask ignores (PT_GNU_STACK and the RISC-V
 * attributes, or GNU_RELRO on AArch64) into PT_NOTEs over the unloaded tail: the first holds
 * LOADER_NOTES valid foreign notes (960 bytes), so its walk advances past them,
 * and the second spans 1 KiB from the same offset. The loader must walk each
 * PT_NOTE from its own start: carrying the first walk's position into the
 * second read wrote that read up to 960 bytes past the loader's 1 KiB note
 * buffer.
 */
#define LOADER_NOTES 48
static int mutate_loader_notes(const char *path)
{
    uint32_t notes[LOADER_NOTES * 5];
    int fd = open(path, O_RDWR);
    Elf64_Ehdr ehdr;
    Elf64_Phdr ph;
    off_t slot[2];
    uint64_t tail = 0;
    struct stat st;
    int nslot = 0;
    int status = EOK;

    if (fd == -1)
        return errno;
    for (int i = 0; i < LOADER_NOTES; i++) {
        /* namesz, descsz, type, "GNU" and a zero descriptor */
        notes[i * 5] = 4;
        notes[i * 5 + 1] = 4;
        notes[i * 5 + 2] = 0x3f0 + (uint32_t) i;
        notes[i * 5 + 3] = 0x00554e47;
        notes[i * 5 + 4] = 0;
    }
    if (fstat(fd, &st) != 0 ||
        pread(fd, &ehdr, sizeof ehdr, 0) != (ssize_t) sizeof ehdr ||
        ehdr.e_phentsize != sizeof ph) {
        (void) close(fd);
        return ENOEXEC;
    }
    for (Elf64_Half i = 0; i < ehdr.e_phnum; i++) {
        off_t off = (off_t) ehdr.e_phoff + (off_t) i * (off_t) sizeof ph;

        if (pread(fd, &ph, sizeof ph, off) != (ssize_t) sizeof ph) {
            (void) close(fd);
            return EIO;
        }
        if (ph.p_type == PT_LOAD && ph.p_offset + ph.p_filesz > tail)
            tail = ph.p_offset + ph.p_filesz;
        else if ((ph.p_type == LOADER_PT_GNU_STACK ||
                  ph.p_type == LOADER_PT_NOTE_SPARE) &&
                 nslot < 2)
            slot[nslot++] = off;
    }
    tail = (tail + 3) & ~(uint64_t) 3;
    if (nslot < 2 || tail + 1024 > (uint64_t) st.st_size) {
        (void) close(fd);
        return ENOEXEC;
    }
    if (pwrite(fd, notes, sizeof notes, (off_t) tail) != (ssize_t) sizeof notes)
        status = EIO;
    for (int i = 0; i < 2 && status == EOK; i++) {
        memset(&ph, 0, sizeof ph);
        ph.p_type = PT_NOTE;
        ph.p_flags = PF_R;
        ph.p_offset = tail;
        ph.p_filesz = i ? 1024 : sizeof notes;
        ph.p_align = 4;
        if (pwrite(fd, &ph, sizeof ph, slot[i]) != (ssize_t) sizeof ph)
            status = EIO;
    }
    if (close(fd) != 0 && status == EOK)
        status = errno;
    return status;
}

/* /bin/true copied to /dev/shmem/name with extra zero bytes after it and
 * rewritten by mutate must load and run; what is the check's detail.
 */
static void check_loader_runs(const char *name,
                              size_t extra,
                              int (*mutate)(const char *),
                              const char *what)
{
    char path[64];
    char *argv[] = {(char *) "true", NULL}; /* the toolbox applet */
    int child_status = -1;
    pid_t pid;
    int status;

    (void) snprintf(path, sizeof(path), "/dev/shmem/%s", name);
    status = copy_loader_fixture_extra(path, extra);
    if (status == EOK)
        status = mutate(path);
    if (status == EOK)
        status = posix_spawn(&pid, path, NULL, NULL, argv, NULL);
    if (status != EOK)
        test_fail(name, strerror(status));
    else
        check(test_waitpid(pid, &child_status) == pid && WIFEXITED(child_status) &&
                  WEXITSTATUS(child_status) == 0,
              name, what);
    (void) unlink(path);
}

/* The most program headers the loader takes (loader-elf.c). */
#define LOADER_PHNUM_MAX 64

/* Move the program headers to the end of the file (the LOADER_PHNUM_MAX *
 * Elf64_Phdr bytes copy_loader_fixture_extra added there) and pad them with
 * PT_NULL entries to LOADER_PHNUM_MAX. PT_PHDR still names the original table,
 * which the dynamic linker reads from memory. The loader then takes its
 * largest image, with a PT_INTERP, down its deepest path: the executable's
 * headers and the interpreter's segments at once.
 */
static int mutate_loader_phnum_max(const char *path)
{
    Elf64_Phdr table[LOADER_PHNUM_MAX];
    int fd = open(path, O_RDWR);
    Elf64_Ehdr ehdr;
    struct stat st;
    off_t at;
    int status = EOK;

    if (fd == -1)
        return errno;
    memset(table, 0, sizeof table);
    if (fstat(fd, &st) != 0 ||
        pread(fd, &ehdr, sizeof ehdr, 0) != (ssize_t) sizeof ehdr ||
        ehdr.e_phentsize != sizeof table[0] || ehdr.e_phnum == 0 ||
        ehdr.e_phnum > LOADER_PHNUM_MAX ||
        st.st_size < (off_t) sizeof table ||
        pread(fd, table, ehdr.e_phnum * sizeof table[0],
              (off_t) ehdr.e_phoff) !=
            (ssize_t) (ehdr.e_phnum * sizeof table[0])) {
        (void) close(fd);
        return ENOEXEC;
    }
    at = (st.st_size - (off_t) sizeof table) & ~(off_t) 7;
    ehdr.e_phoff = (Elf64_Off) at;
    ehdr.e_phnum = LOADER_PHNUM_MAX;
    if (pwrite(fd, table, sizeof table, at) != (ssize_t) sizeof table ||
        pwrite(fd, &ehdr, sizeof ehdr, 0) != (ssize_t) sizeof ehdr)
        status = EIO;
    if (close(fd) != 0 && status == EOK)
        status = errno;
    return status;
}

/* Bytes copy_loader_fixture_extra must add for mutate_loader_long_interp. */
#define LOADER_LONG_INTERP_EXTRA \
    (LOADER_PHNUM_MAX * sizeof(Elf64_Phdr) + PATH_MAX + 8)

/* mutate_loader_phnum_max, then name the interpreter by a path that fills
 * PATH_MAX bytes with its NUL, written ahead of the moved program headers.
 */
static int mutate_loader_long_interp(const char *path)
{
    char name[PATH_MAX], real[PATH_MAX];
    Elf64_Ehdr ehdr;
    Elf64_Phdr ph;
    size_t len = 0;
    off_t slot = 0;
    int status = mutate_loader_phnum_max(path);
    int fd;

    if (status != EOK)
        return status;
    if ((fd = open(path, O_RDWR)) == -1)
        return errno;
    status = ENOEXEC;
    if (pread(fd, &ehdr, sizeof ehdr, 0) != (ssize_t) sizeof ehdr)
        goto out;
    for (Elf64_Half i = 0; i < ehdr.e_phnum && !slot; i++) {
        off_t off = (off_t) ehdr.e_phoff + (off_t) i * (off_t) sizeof ph;

        if (pread(fd, &ph, sizeof ph, off) != (ssize_t) sizeof ph)
            goto out;
        if (ph.p_type == PT_INTERP)
            slot = off;
    }
    if (!slot || ph.p_filesz < 2 || ph.p_filesz > PATH_MAX / 2 ||
        pread(fd, real, ph.p_filesz, (off_t) ph.p_offset) !=
            (ssize_t) ph.p_filesz ||
        real[0] != '/')
        goto out;
    /* "/." components, and a doubled slash when one byte is left over. */
    while (len + 2 + ph.p_filesz <= PATH_MAX) {
        memcpy(name + len, "/.", 2);
        len += 2;
    }
    if (len + ph.p_filesz < PATH_MAX)
        name[len++] = '/';
    memcpy(name + len, real, ph.p_filesz);
    ph.p_filesz = PATH_MAX;
    ph.p_offset = ehdr.e_phoff - PATH_MAX;
    if (pwrite(fd, name, PATH_MAX, (off_t) ph.p_offset) != PATH_MAX ||
        pwrite(fd, &ph, sizeof ph, slot) != (ssize_t) sizeof ph)
        goto out;
    status = EOK;
out:
    if (close(fd) != 0 && status == EOK)
        status = errno;
    return status;
}

static int loader_execvp_child(const char *name)
{
    char *argv[] = {(char *) name, NULL};

    if (setenv("PATH", "/dev/shmem", 1) != 0)
        return EXIT_FAILURE;
    errno = 0;
    (void) execvp(name, argv);
    return errno == ENOEXEC ? LOADER_EXPECTED_ENOEXEC : EXIT_FAILURE;
}

static int spawn_full_fd_child(void)
{
    /* Sized above the RTMux fd ceiling (_IOSERV_CLIENT_FD_MAX == 1024, default
     * _SC_OPEN_MAX 1000) so the fill loop is guaranteed to hit EMFILE on the
     * target. This test runs on RTMux, not the host — do not expect it to fill
     * a table whose RLIMIT_NOFILE exceeds this bound.
     */
    enum { FILL_FD_MAX = 1100 };
    posix_spawn_file_actions_t actions;
    char *argv[] = {"true", NULL};
    int fds[FILL_FD_MAX];
    unsigned nfds = 0;
    bool filled = false;
    pid_t pid = (pid_t) -1;
    int status = 0;
    int rc;

    rc = posix_spawn_file_actions_init(&actions);
    if (rc != EOK) {
        printf("spawn-full-fd: init rc=%d\n", rc);
        return EXIT_FAILURE;
    }

    for (unsigned i = 0; i < FILL_FD_MAX; i++) {
        int fd = open("/dev/null", O_RDONLY);

        if (fd == -1) {
            filled = errno == EMFILE;
            break;
        }
        fds[nfds++] = fd;
    }

    if (!filled || nfds == 0) {
        printf("spawn-full-fd: did not fill table nfds=%u errno=%d\n", nfds,
               errno);
        goto fail;
    }
    rc = posix_spawn_file_actions_addclose(&actions, fds[0]);
    if (rc != EOK) {
        printf("spawn-full-fd: addclose rc=%d fd=%d nfds=%u\n", rc, fds[0],
               nfds);
        goto fail;
    }

    rc = posix_spawn(&pid, "/bin/true", &actions, NULL, argv, NULL);
    if (rc != EOK || pid <= 0) {
        printf("spawn-full-fd: spawn rc=%d pid=%d nfds=%u\n", rc, pid, nfds);
        goto fail;
    }
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        printf("spawn-full-fd: child status=0x%x nfds=%u\n", status, nfds);
        goto fail;
    }

    (void) posix_spawn_file_actions_destroy(&actions);
    while (nfds)
        (void) close(fds[--nfds]);
    return EXIT_SUCCESS;

fail:
    (void) posix_spawn_file_actions_destroy(&actions);
    while (nfds)
        (void) close(fds[--nfds]);
    return EXIT_FAILURE;
}

static void check_loader_execvp_rejects(const char *name,
                                        enum loader_mutation mutation)
{
    char path[64];

    (void) snprintf(path, sizeof(path), "/dev/shmem/%s", name);
    int status = copy_loader_fixture(path);
    if (status == EOK)
        status = mutate_loader_fixture(path, mutation);
    if (status != EOK) {
        test_fail(name, strerror(status));
        (void) unlink(path);
        return;
    }

    char *argv[] = {
        "syscall_testing",
        "--loader-execvp-child",
        (char *) name,
        NULL,
    };
    pid_t pid;
    status = posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL);
    if (status != EOK) {
        test_fail(name, strerror(status));
    } else {
        int child_status;

        status = waitpid(pid, &child_status, 0);
        check(status == pid && WIFEXITED(child_status) &&
                  WEXITSTATUS(child_status) == LOADER_EXPECTED_ENOEXEC,
              name, "execvp must reject malformed ELF before shell fallback");
    }
    (void) unlink(path);
}

/* Child half of the set-id loader test: run as uid 1000 and spawn the set-id
 * probes and their plain twin with LD_PRELOAD naming either a file that does
 * not exist or a real object (preload-probe.so). A loader that honours
 * LD_PRELOAD rejects the missing library before main() runs, and puts the real
 * one in the probe's symbol scope (status bit 5); a set-id image must ignore
 * the variable (secure mode) and run without it. Status bits are described in
 * setuid-probe.c.
 */
#define PRELOAD_BAD "LD_PRELOAD=/nonexistent/preload.so"
#define PRELOAD_REAL "LD_PRELOAD=/lib/preload-probe.so"
#define PROBE_PRELOADED 32

static int setid_probe_status(const char *path, const char *preload)
{
    char *env[] = {(char *) preload, NULL};
    char *env_none[] = {NULL};
    char *argv[] = {"probe", NULL};
    int status;
    pid_t pid;

    if (posix_spawn(&pid, path, NULL, NULL, argv, preload ? env : env_none) != 0 ||
        waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
        return -1;
    return WEXITSTATUS(status);
}

/* --cred-alloc-failure: a credential change whose new credential cannot be
 * allocated fails with EAGAIN and leaves the process its old one. This process
 * first takes an effective gid no other process has, so its credential is its
 * own (one link); a CONFIG_DEBUG_INJECT kernel then fails the allocation of
 * the next new credential for it (FAIL_NEXT_CRED_ALLOC) and a setuid to a uid
 * nobody has needs one. A change that dropped the old link before allocating
 * freed the credential the process still named, so its ids and groups read
 * back from freed memory and soul.credential.used fell by one. A child of this
 * process then needs a credential of its own too (its saved gid is the unique
 * effective one): with that allocation failed, posix_spawn fails with EAGAIN
 * and leaves no process and no credential. The helper that arms that failure
 * starts before the gid is taken, so no live process shares such a credential.
 * Return value: TC_EXIT_SKIP without fault injection or root, else 0.
 */
#define CRED_FAIL_BASE 46000

static void cred_alloc_failure_create(struct inject_serve *helper)
{
    static const char *const keys[] = {"soul.credential.used",
                                       "soul.process.used"};
    char *argv[] = {"true", NULL};
    long before[2] = {-1, -1}, after[2] = {-1, -1};
    int armed, consumed, rc, status = 0;
    char detail[200];
    pid_t pid = -1;

    if (kstats_quiet(-1, keys, before, 2) != 0) {
        test_fail("cred alloc failure fixture", "no kstats");
        return;
    }
    armed = inject_serve_cmd(helper, "fail-cred-alloc %d", (int) getpid());
    rc = armed == 0 ? posix_spawn(&pid, "/bin/true", NULL, NULL, argv, NULL)
                    : -1;
    consumed = inject_serve_cmd(helper, "alloc-status consumed") == 0;
    if (rc == 0)
        (void) test_waitpid(pid, &status);
    if (kstats_quiet(-1, keys, after, 2) != 0)
        after[0] = after[1] = -1;
    snprintf(detail, sizeof detail,
             "armed=%d spawn=%d consumed=%d; %s %ld/%ld, %s %ld/%ld", armed, rc,
             consumed, keys[0], before[0], after[0], keys[1], before[1],
             after[1]);
    check(armed == 0 && rc == EAGAIN && consumed && after[0] == before[0] &&
              after[1] == before[1],
          "a process that cannot get its credential is not created", detail);
}

int cred_alloc_failure(void)
{
    static const char *const used_key = "soul.credential.used";
    gid_t groups[NGROUPS_MAX], back[NGROUPS_MAX];
    struct inject_serve helper;
    char detail[256];
    long before = -1, after = -1;
    uid_t ruid, euid;
    gid_t rgid, egid;
    int ng, n, rc, err, consumed;

    if (geteuid() != 0)
        return TC_EXIT_SKIP;
    /* One helper for every inject command: a helper process started for one
     * may still be going, with its credential, when the next count is read.
     */
    rc = inject_serve_start(&helper);
    if (rc == ENOENT) /* no /bin/inject: built without fault injection */
        return TC_EXIT_SKIP;
    if (rc != 0) {
        test_fail("cred alloc failure fixture",
                  "the inject helper did not start");
        return 0;
    }
    if (inject_serve_cmd(&helper, "alloc-status") != 0) {
        inject_serve_stop(&helper);
        return TC_EXIT_SKIP;
    }
    if (setegid((gid_t) (CRED_FAIL_BASE + getpid() % 1000)) != 0) {
        test_fail("cred alloc failure fixture", strerror(errno));
        goto out;
    }
    ruid = getuid();
    euid = geteuid();
    rgid = getgid();
    egid = getegid();
    ng = getgroups(NGROUPS_MAX, groups);
    /* The two readings bracket only the setuid. */
    if (ng < 0 ||
        inject_serve_cmd(&helper, "fail-cred-alloc %d", (int) getpid()) != 0 ||
        kstats_quiet(-1, &used_key, &before, 1) != 0) {
        test_fail("cred alloc failure fixture",
                  "no groups, arm refused or no kstats");
        goto out;
    }
    errno = 0;
    rc = setuid((uid_t) (CRED_FAIL_BASE + 1000 + getpid() % 1000));
    err = errno;
    if (kstats_quiet(-1, &used_key, &after, 1) != 0)
        after = -1;
    consumed = inject_serve_cmd(&helper, "alloc-status consumed") == 0;
    n = getgroups(NGROUPS_MAX, back);
    snprintf(detail, sizeof detail,
             "setuid rc=%d errno=%d consumed=%d; uid %d/%d gid %d/%d (were "
             "%d/%d %d/%d); %d groups (were %d); %s %ld before, %ld after",
             rc, err, consumed, (int) getuid(), (int) geteuid(),
             (int) getgid(), (int) getegid(), (int) ruid, (int) euid,
             (int) rgid, (int) egid, n, ng, used_key, before, after);
    printf("  INFO  cred alloc failure: %s\n", detail);
    check(rc == -1 && err == EAGAIN && consumed,
          "a credential change that cannot allocate fails with EAGAIN",
          detail);
    check(getuid() == ruid && geteuid() == euid && getgid() == rgid &&
              getegid() == egid && n == ng &&
              memcmp(back, groups, (size_t) ng * sizeof groups[0]) == 0 &&
              after == before,
          "a failed credential change leaves the old credential", detail);
    cred_alloc_failure_create(&helper);
out:
    inject_serve_stop(&helper);
    return 0;
}

/* Child half: become (ruid, euid) with gid 1000, then spawn the root-owned
 * set-uid probe. Secure mode follows the spawner's REAL uid versus the image
 * owner (0): real != 0 means secure (LD_PRELOAD ignored, issetugid() true) even
 * when the effective uid is 0; real == 0 means a normal load that honours
 * LD_PRELOAD. The probe's effective uid is 0 either way. The gid side is the
 * root-owned set-gid probe: the spawner's gid 1000 differs from the owner's 0,
 * so it is always secure.
 */
static int setid_loader_child(uid_t ruid, uid_t euid)
{
    int st;

    if (setgid(1000) != 0)
        return 2;
    if (ruid == 1000 && euid == 1000) {
        if (setuid(1000) != 0)
            return 2;
    } else if (setreuid(ruid, euid) != 0) {
        return 2;
    }
    if (getuid() != ruid || geteuid() != euid)
        return 2;
    st = setid_probe_status("/bin/setuid-probe", PRELOAD_BAD);
    if (ruid != 0) {
        if (st != 8 + 2 + 4)
            return 3;
    } else if (st < 0 || (st & 8)) {
        return 4; /* real uid is the owner: LD_PRELOAD must be honoured */
    }
    /* real object: ignored when secure, in scope otherwise */
    st = setid_probe_status("/bin/setuid-probe", PRELOAD_REAL);
    if (st != (ruid != 0 ? 8 + 2 + 4 : 8 + 4 + PROBE_PRELOADED))
        return 8;
    if (setid_probe_status("/bin/setuid-probe", NULL) !=
        (ruid != 0 ? 8 + 2 + 4 : 8 + 4))
        return 5;
    if (ruid != 1000 || euid != 1000)
        return 0;
    /* plain, no preload: runs, nothing set-id */
    if (setid_probe_status("/bin/setuid-probe-plain", NULL) != 8)
        return 6;
    /* plain, real preload: honoured, and its libc reference resolves */
    if (setid_probe_status("/bin/setuid-probe-plain", PRELOAD_REAL) !=
        8 + PROBE_PRELOADED)
        return 9;
    /* set-gid: secure by gid alone, so the preload is ignored; egid is 0 */
    st = setid_probe_status("/bin/setgid-probe", PRELOAD_REAL);
    if (st < 0 || (st & (8 + 2 + 16 + PROBE_PRELOADED)) != 8 + 2 + 16)
        return 10;
    /* plain, bad preload: the loader honours it and refuses to start main() */
    return setid_probe_status("/bin/setuid-probe-plain", PRELOAD_BAD) == 0 ? 0
                                                                           : 7;
}

static void test_setid_loader(void)
{
    static const struct {
        const char *ids;
        const char *name;
    } cases[] = {
        {"1000 1000", "loader-negative setid ruid=euid=1000"},
        {"1000 0", "loader-negative setid ruid=1000 euid=0"},
        {"0 1000", "loader-negative setid ruid=0 euid=1000"},
        {"0 0", "loader-negative setid ruid=euid=0"},
    };
    char buf[160];

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char *argv[] = {"syscall_testing", "--setid-loader-child", NULL, NULL,
                        NULL};
        char ids[16];
        char *sp;
        int status = -1;
        pid_t pid;

        snprintf(ids, sizeof ids, "%s", cases[i].ids);
        sp = strchr(ids, ' ');
        *sp = '\0';
        argv[2] = ids;
        argv[3] = sp + 1;
        if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv,
                        NULL) != 0) {
            test_fail(cases[i].name, strerror(errno));
            continue;
        }
        snprintf(buf, sizeof buf,
                 "set-id secure mode must follow the real uid, plain images "
                 "must honour LD_PRELOAD (child rc %d)",
                 (waitpid(pid, &status, 0) == pid && WIFEXITED(status))
                     ? WEXITSTATUS(status)
                     : -1);
        check(status == 0, cases[i].name, buf);
    }
}

static void test_loader_negative_subset(void)
{
    check_loader_rejects("loader-negative malformed-phdr",
                         LOADER_MUTATE_PHENTSIZE);
    check_loader_execvp_rejects("loader-negative execvp-phdr",
                                LOADER_MUTATE_PHENTSIZE);
    check_loader_rejects("loader-negative bad-size", LOADER_MUTATE_LOAD_SIZE);
    check_loader_rejects("loader-negative writable-exec",
                         LOADER_MUTATE_LOAD_WX);
    /* PT_INTERP: at most one, read from the file and NUL-terminated there. */
    check_loader_rejects("loader-negative interp-dup", LOADER_MUTATE_INTERP_DUP);
    check_loader_rejects("loader-negative interp-unterminated",
                         LOADER_MUTATE_INTERP_UNTERM);
    check_loader_rejects("loader-negative interp-outside",
                         LOADER_MUTATE_INTERP_OUTSIDE);
    /* An image with two PT_NOTEs (mutate_loader_notes) must load and run: a
     * regression run of the loader's per-PT_NOTE walk. Each walk keeps its note
     * position local to its own PT_NOTE, so no position can carry over from the
     * first; this run only shows the image still loads.
     */
    check_loader_runs("loader-negative two-notes", 1024, mutate_loader_notes,
                      "an image with two PT_NOTEs must load and run");
    /* The most program headers the loader takes and a PT_INTERP
     * (mutate_loader_phnum_max).
     */
    check_loader_runs("loader-negative 64-phdrs-interp", LOADER_PHNUM_MAX * sizeof(Elf64_Phdr) + 8,
                      mutate_loader_phnum_max,
                      "an image with 64 program headers and a PT_INTERP must load and run");
    /* A PT_INTERP path as long as a pathname may be. */
    check_loader_runs("loader-negative longest-interp", LOADER_LONG_INTERP_EXTRA,
                      mutate_loader_long_interp,
                      "an image whose interpreter path fills PATH_MAX must load and run");
    test_setid_loader();
}

/* Out-of-range system calls, and faulting children, in a loop. Each must come
 * back with the documented result every time, and the kernel's report of each
 * is rate-limited per call site: scripts/qemu-regress.sh counts the
 * "ecall: invalid syscall" and "user fault:" lines this mode prints against
 * KPRINTF_RL_BURST + ceil(N / KPRINTF_RL_INTERVAL) + 1.
 */
#define BAD_SYSCALL_CALLS 100000
#define CRASH_LOOP_CHILDREN 40

/* Raw zero-argument trap. Decodes the result the way libc's __sc_err does: a
 * negative a0 is a negated errno.
 */
static long raw_kcall0_err(long n)
{
#ifdef __aarch64__
    register long x8 __asm__("x8") = n;
    register long a0 __asm__("x0");

    __asm__ volatile("svc #0" : "=r"(a0) : "r"(x8) : "memory");
#else
    register long a7 __asm__("a7") = n;
    register long a0 __asm__("a0");

    __asm__ volatile("ecall" : "=r"(a0) : "r"(a7) : "memory");
#endif
    if (a0 < 0) {
        errno = (int) -a0;
        return -1;
    }
    return a0;
}

static void test_bad_syscall_enosys(void)
{
    /* Just past the table, far past it, all ones, and a number whose low 32
     * bits name a live call (NOP), which must not alias it.
     */
    static const long nums[] = {
        __KSYS_BAD, __KSYS_BAD + 1, 0x7fffffffL, -1L,
        (long) ((1UL << 32) | __KSYS_NOP),
    };
    const size_t nnums = sizeof nums / sizeof nums[0];
    long wrong = 0;
    int first_errno = 0;
    char detail[80];

    for (long i = 0; i < BAD_SYSCALL_CALLS; i++) {
        errno = 0;
        if (raw_kcall0_err(nums[(size_t) i % nnums]) != -1 || errno != ENOSYS) {
            if (!wrong++)
                first_errno = errno;
        }
    }
    snprintf(detail, sizeof detail, "%ld of %d calls wrong, first errno=%d",
             wrong, BAD_SYSCALL_CALLS, first_errno);
    FAULT_RECOVERY_CHECK(bad_syscall_enosys, wrong == 0, detail);
    if (!wrong)
        FAULT_RECOVERY_EVENT("illegal-syscall", "deny", "out-of-range-call",
                             "return-ENOSYS");
}

static void test_crash_loop(void)
{
    int reaped = 0;

    for (int i = 0; i < CRASH_LOOP_CHILDREN; i++) {
        char *argv[] = {"syscall_testing", "--fault-sigsegv", NULL};
        pid_t pid;
        int status;

        if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv,
                        NULL) != EOK)
            break;
        if (waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) &&
            WTERMSIG(status) == SIGSEGV)
            reaped++;
    }
    FAULT_RECOVERY_CHECK(crash_loop, reaped == CRASH_LOOP_CHILDREN,
                         "every faulting child must be reaped with SIGSEGV");
}

static void test_fault_recovery_subset(void)
{
    int msg = 0;
    int reply = 0;
    int rc;

    rc = syscall_priv(999, NULL) == -EPERM;
    FAULT_RECOVERY_CHECK(illegal_syscall, rc,
                         "unsupported private calls must fail closed");
    if (rc)
        FAULT_RECOVERY_EVENT("illegal-syscall", "deny",
                             "unsupported-private-call", "return-EPERM");

    errno = 0;
    rc = msg_send_cap(0x100000000ULL, &msg, sizeof(msg), &reply,
                      sizeof(reply));
    rc = rc == -1 && errno == EBADF;
    FAULT_RECOVERY_CHECK(invalid_capability, rc,
                         "malformed endpoint caps must not authorize IPC");
    if (rc)
        FAULT_RECOVERY_EVENT("invalid-capability", "deny", "malformed-cap",
                             "return-EBADF");

    FAULT_RECOVERY_SPAWN_SIG(user_page_fault, "user-page-fault",
                             "--fault-sigsegv", SIGSEGV);
    FAULT_RECOVERY_SPAWN_SIG(readonly_write_fault, "user-page-fault",
                             "--fault-mprotect-ro", SIGSEGV);
    /* Stack overflow onto the guard page, main thread then worker. */
    FAULT_RECOVERY_SPAWN_SIG(main_stack_overflow, "user-page-fault",
                             "--fault-main-stack-overflow", SIGSEGV);
    FAULT_RECOVERY_SPAWN_SIG(worker_stack_overflow, "user-page-fault",
                             "--fault-worker-stack-overflow", SIGSEGV);
    /* RLIMIT_CPU: the kernel ends the spinning child with SIGXCPU. Its report
     * names no address (the harness checks addr=0).
     */
    FAULT_RECOVERY_SPAWN_SIG(cpu_limit, "cpu-limit", "--rlimit-cpu-child", SIGXCPU);

    test_bad_syscall_enosys();
    test_crash_loop();
}

/* fdt-reserved-memory: fill RAM and check that no frame handed out lies in a
 * range the device tree reserved. The ranges are the fixture
 * scripts/qemu-regress.sh builds for that mode (setup_fdt_resv_or_skip): two
 * no-map reg pairs in one /reserved-memory child, a plain child, a reusable
 * child, a /memreserve/ entry, and the 24 no-map rtmux-resv-nomap children.
 * Keep the two in step.
 */
#define RESV_FILL_CHUNK (1UL << 20)
#define RESV_FILL_MAX_MAPS 8192

static const struct {
    uint64_t start, end;
} resv_fixture[] = {
    {0x8c000000UL, 0x8c010000UL}, /* mmode_resv0, first reg pair, no-map */
    {0x8c100000UL, 0x8c110000UL}, /* mmode_resv0, second reg pair */
    {0x8c200000UL, 0x8c220000UL}, /* rtmux-resv-test, plain */
    {0x8c300000UL, 0x8c310000UL}, /* rtmux-resv-reusable, reusable */
    {0x8c400000UL, 0x8c410000UL}, /* /memreserve/ */
};

/* rtmux-resv-nomap0..23: 64 KiB no-map children, one every 128 KiB. */
#define RESV_NOMAP_BASE 0x8c900000UL
#define RESV_NOMAP_STEP 0x20000UL
#define RESV_NOMAP_SIZE 0x10000UL
#define RESV_NOMAP_COUNT 24

/* Count a hit if the run [pa, pa + run) touches the range [start, end). */
static void resv_note(off_t pa,
                      size_t run,
                      uint64_t start,
                      uint64_t end,
                      unsigned long *inside)
{
    if ((uint64_t) pa < end && (uint64_t) pa + run > start) {
        (*inside)++;
        if (*inside == 1)
            printf("resv-fill: run at pa %#llx+%#zx is reserved\n",
                   (unsigned long long) pa, run);
    }
}

/* Count the physically contiguous runs of [p, p + len) that touch a fixture
 * range (once per range touched); a page whose physical address is unknown
 * counts in *unknown. One query covers each run.
 */
static void resv_check(unsigned char *p,
                       size_t len,
                       unsigned long *inside,
                       unsigned long *unknown)
{
    for (size_t off = 0; off < len; off += __PAGESIZE)
        p[off] = 0x5a;
    for (size_t off = 0; off < len;) {
        off_t pa;
        size_t run;

        /* mem_offset, not posix_mem_offset: POSIX answers only for a memory
         * object, and this is anonymous memory.
         */
        if (mem_offset(p + off, NOFD, len - off, &pa, &run) || run == 0) {
            (*unknown)++;
            off += __PAGESIZE;
            continue;
        }
        if (run > len - off)
            run = len - off;
        for (size_t r = 0; r < sizeof resv_fixture / sizeof resv_fixture[0];
             r++)
            resv_note(pa, run, resv_fixture[r].start, resv_fixture[r].end,
                      inside);
        for (uint64_t r = 0; r < RESV_NOMAP_COUNT; r++) {
            uint64_t start = RESV_NOMAP_BASE + r * RESV_NOMAP_STEP;

            resv_note(pa, run, start, start + RESV_NOMAP_SIZE, inside);
        }
        off += (run + __PAGESIZE - 1) & ~(size_t) (__PAGESIZE - 1);
    }
}

/* Map 1 MiB chunks until that fails, then halve the size on each failure down
 * to a single page, so the fill reaches the frames a fragmented free pool still
 * holds.
 */
static int resv_fill(void)
{
    static void *maps[RESV_FILL_MAX_MAPS];
    static size_t lens[RESV_FILL_MAX_MAPS];
    unsigned nmaps = 0;
    unsigned long pages = 0, inside = 0, unknown = 0;
    size_t len = RESV_FILL_CHUNK;

    while (nmaps < RESV_FILL_MAX_MAPS) {
        unsigned char *p = mmap(NULL, len, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANON, NOFD, 0);

        if (p == MAP_FAILED) {
            if (len == __PAGESIZE)
                break;
            len /= 2;
            continue;
        }
        maps[nmaps] = p;
        lens[nmaps++] = len;
        pages += len / __PAGESIZE;
        resv_check(p, len, &inside, &unknown);
    }
    for (unsigned i = 0; i < nmaps; i++)
        munmap(maps[i], lens[i]);
    printf("resv-fill: maps=%u pages=%lu inside=%lu unknown=%lu%s\n", nmaps,
           pages, inside, unknown,
           nmaps == RESV_FILL_MAX_MAPS ? " (map cap reached)" : "");
    check(pages > 0 && unknown == 0 && nmaps < RESV_FILL_MAX_MAPS,
          "fdt-reserved-memory fill",
          "the fill must run RAM dry and learn every page's address");
    check(inside == 0, "fdt-reserved-memory outside",
          "no frame may come from a reserved range");
    return finish(1);
}

/* --laps N MODE [ARG ...]: run one suite mode N times in one boot. Each lap
 * spawns this binary as "syscall_testing MODE ARG ..." and waits for it, so a lap starts from a
 * fresh process the way a single run does, and passes when the child exits 0.
 * The cumulative failure count decides the exit status.
 */
static int run_mode_laps(const char *prog, int laps, int argc, char *argv[])
{
    char *child_argv[argc + 2];
    int total_failed = 0;

    child_argv[0] = "syscall_testing";
    for (int i = 0; i < argc; i++)
        child_argv[i + 1] = argv[i];
    child_argv[argc + 1] = NULL;
    for (int lap = 1; lap <= laps; lap++) {
        pid_t pid;
        int status = 0;
        int rc;

        printf("lap=%d BEGIN %s\n", lap, argv[0]);
        (void) fflush(stdout);
        rc = posix_spawn(&pid, prog, NULL, NULL, child_argv, test_initial_envp);
        if (rc != EOK) {
            printf("lap=%d spawn: %s\n", lap, strerror(rc));
        } else if (waitpid(pid, &status, 0) != pid) {
            printf("lap=%d waitpid: %s\n", lap, strerror(errno));
            rc = -1;
        } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            printf("lap=%d wait status %#x\n", lap, (unsigned) status);
            rc = -1;
        }
        total_failed += rc != EOK;
        printf("lap=%d %s\n", lap, rc != EOK ? "FAIL" : "PASS");
    }
    printf("laps: %d of %d passed\n", laps - total_failed, laps);
    return total_failed ? EXIT_FAILURE : EXIT_SUCCESS;
}

/* --laps N: rerun every suite N times in one boot. Each lap resets the per-lap
 * counters, and leak_lap_check() compares the live kernel gauges with their
 * lap-1 values; the cumulative failure count decides the exit status. With
 * seconds above 0 (the soak, soak.c) no lap starts once that many seconds have
 * passed, and laps may then be INT_MAX.
 */
int run_laps(int laps, long seconds)
{
    struct sched_param start;
    struct timespec t0, now_ts;
    int start_policy;
    int have_start;
    int total_failed = 0;
    int lap;
    struct __rtmux_mallocstats ms;

    /* Suites change this thread's scheduling and some leave it changed for the
     * cases after them in the same lap (sync leaves it at FIFO 20). Each lap
     * starts from the state the process began with, so that a lap repeats the
     * first: a case that spins threads at the inherited priority would
     * otherwise run them at FIFO 20 on one hart and never get the hart back.
     */
    memset(&start, 0, sizeof start);
    start_policy = __sched_get(0, 0, &start); /* the policy, or -1 */
    have_start = start_policy != -1;
    if (!have_start)
        printf("laps: could not read the starting scheduling: %s\n",
               strerror(errno));
    (void) clock_gettime(CLOCK_MONOTONIC, &t0);
    for (lap = 1; lap <= laps; lap++) {
        struct sched_param now;
        int policy;
        int lap_failed;

        /* The whole timestamp: the seconds alone can stop a lap short by up
         * to a second.
         */
        (void) clock_gettime(CLOCK_MONOTONIC, &now_ts);
        if (seconds > 0 &&
            (now_ts.tv_sec - t0.tv_sec) * 1000000000L + (now_ts.tv_nsec - t0.tv_nsec) >=
                seconds * 1000000000L)
            break;

        /* A lap that cannot start from that state is not run: it would not
         * repeat the first, and could hang on the inherited priority.
         */
        if (!have_start || __sched_set(0, 0, start_policy, &start) != EOK) {
            printf("lap=%d could not restore the starting scheduling\n", lap);
            printf("lap=%d FAIL\n", lap);
            total_failed++;
            continue;
        }
        policy = __sched_get(0, 0, &now);
        if (policy != -1)
            printf("lap=%d sched policy=%d priority=%d\n", lap, policy,
                   now.sched_priority);
        suite_counts = (struct test_counts) {0};
        printf("lap=%d BEGIN\n", lap);
        for (size_t i = 0; i < sizeof test_suites / sizeof test_suites[0]; i++) {
            printf("lap=%d suite=%s phase=start mono_ns=%llu\n", lap,
                   test_suites[i].name, (unsigned long long) test_mono_ns());
            printf("%s[%s]\n", i == 0 ? "" : "\n", test_suites[i].name);
            test_suites[i].run();
            printf("lap=%d suite=%s phase=end mono_ns=%llu\n", lap,
                   test_suites[i].name, (unsigned long long) test_mono_ns());
            printf("lap=%d suite=leak-after-%s phase=start mono_ns=%llu\n", lap,
                   test_suites[i].name, (unsigned long long) test_mono_ns());
            leak_suite_delta(lap, test_suites[i].name);
            printf("lap=%d suite=leak-after-%s phase=end mono_ns=%llu\n", lap,
                   test_suites[i].name, (unsigned long long) test_mono_ns());
        }
        lap_failed = suite_counts.failed + leak_lap_check(lap);
        tc_summary(&suite_counts);
        /* A lap that ran no case (every one skipped) is not a pass. */
        if (!lap_failed && tc_status(&suite_counts, 1))
            lap_failed = 1;
        total_failed += lap_failed;
        /* This process's own heap at the lap's end (libc's counters): with a
         * soak's census of physical memory it tells memory the suite's process
         * keeps across laps from memory the system keeps (docs/kstats.md).
         */
        if (__rtmux_mallocstats(&ms) == 0)
            printf("lap=%d heap bytes_in_use=%llu bytes_peak=%llu morecore=%llu\n", lap,
                   ms.bytes_in_use, ms.bytes_peak, __rtmux_mallocstats_morecore());
        printf("lap=%d %s\n", lap, lap_failed ? "FAIL" : "PASS");
    }
    printf("laps=%d cumulative_failures=%d\n", lap - 1, total_failed);
    return total_failed ? EXIT_FAILURE : EXIT_SUCCESS;
}

char **test_initial_envp;
mode_t test_initial_umask;

static void *debug_stale_worker(void *unused)
{
    char byte;
    (void) unused;
    (void) read(STDIN_FILENO, &byte, 1);
    return NULL;
}

static int debug_stale_child(void)
{
    pthread_t tid;
    char done = 'D';

    if (pthread_create(&tid, NULL, debug_stale_worker, NULL) != 0)
        return 1;
    if (write(STDOUT_FILENO, &tid, sizeof tid) != sizeof tid ||
        pthread_join(tid, NULL) != 0 ||
        write(STDOUT_FILENO, &done, 1) != 1)
        return 1;
    (void) read(STDIN_FILENO, &done, 1);
    return 0;
}

int main(int argc, char *argv[])
{
    if (argc == 2 && !strcmp(argv[1], "--loader-fd-baseline"))
        return loader_fd_baseline();
    if (argc == 3 && !strcmp(argv[1], "--loader-fd-baseline-probe"))
        return loader_fd_baseline_probe(argv[2]);
    if (argc == 2 && !strcmp(argv[1], "--debug-stale-child"))
        return debug_stale_child();
    if (argc == 2 && !strcmp(argv[1], "--debug-lifetime-target"))
        return debug_lifetime_target_child();
    if (argc == 4 && !strcmp(argv[1], "--debug-lifetime-owner"))
        return debug_lifetime_owner_child(argc, argv);
    if ((argc == 2 || argc == 3) && !strcmp(argv[1], "--debug-edge-target"))
        return debug_edge_child(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--debug-klc-gap"))
        return debug_klc_gap_child(argv[2]);
    if (argc == 4 && !strcmp(argv[1], "--debug-thaw-stop"))
        return debug_thaw_stop_child(argv[2], argv[3]);
    if (argc == 2 && !strcmp(argv[1], "--debug-stop-park"))
        return debug_stop_park_child();
    if (argc == 2 && !strcmp(argv[1], "--debug-stop-spin"))
        return debug_stop_spin_child();
    if (argc == 2 && !strcmp(argv[1], "--debug-flags-child")) {
        sleep(120);
        return 0;
    }
    size_t i;

    test_initial_envp = argv + argc + 1; /* argv is NULL-terminated, envp follows */
    test_initial_umask = umask(0);
    (void) umask(test_initial_umask);

    if (argc == 2 && !strcmp(argv[1], "--fdmem-scan-occupancy")) {
        test_fdmem_scan_occupancy();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--fdmem-scan-saturation")) {
        test_fdmem_scan_saturation();
        return finish(1);
    }

    if (argc == 4 && !strcmp(argv[1], "--remote-ipc-child"))
        return remote_ipc_child(argv[2], argv[3]);
    if (argc == 4 && !strcmp(argv[1], "--remote-ipc-server"))
        return remote_ipc_server_child(argv[2], argv[3]);
    if (argc == 3 && !strcmp(argv[1], "--dup-reopen-child"))
        return dup_reopen_child(argv[2]);
    if (argc == 2 && !strcmp(argv[1], "--dup-reopen-interferer"))
        return dup_reopen_interferer();
    if (argc == 2 && !strcmp(argv[1], "--loader-exit-child"))
        return loader_exit_child();
    if (argc == 3 && !strcmp(argv[1], "--pthread-cancel-child"))
        return pthread_cancel_child(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--killspawn-child"))
        return killspawn_child(argv[2]);
    if (argc == 4 && !strcmp(argv[1], "--shared-text-child"))
        return shared_text_child(argv[2], argv[3]);
    if (argc == 3 && !strcmp(argv[1], "--stdio-exit-child"))
        return stdio_exit_child(argv[2]);
    if (argc == 2 && !strcmp(argv[1], "--rlimit-cpu-child"))
        return rlimit_cpu_child();
    if (argc == 2 && !strcmp(argv[1], "--thread-exit-child"))
        return thread_exit_child();
    if (argc == 2 && !strcmp(argv[1], "--jobctl-stop-continue")) {
        test_jobctl_stop_continue();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--thread-exit")) {
        test_thread_exit();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--exit-heir-child"))
        return exit_heir_child();
    if (argc == 2 && !strcmp(argv[1], "--exit-flag-child"))
        return exit_flag_child();
    if (argc == 2 && !strcmp(argv[1], "--exit-counted-child"))
        return exit_counted_child();
    if (argc == 2 && !strcmp(argv[1], "--create-window-child"))
        return create_window_child();
    if (argc == 2 && !strcmp(argv[1], "--exit-func-child"))
        return exit_func_child();
    if (argc == 2 && !strcmp(argv[1], "--rlimit-inherit-child"))
        return rlimit_inherit_child();
    if (argc == 2 && !strcmp(argv[1], "--rlimit-inherit-grandchild"))
        return rlimit_inherit_grandchild();
    if (argc >= 2 && !strncmp(argv[1], "--gauge-", 8))
        return gauge_child(argc, argv);
    if (argc == 2 && !strcmp(argv[1], "--fp-isolation-child"))
        return fp_isolation_child();
    if (argc == 2 && !strcmp(argv[1], "--cancel-tls-child"))
        return cancel_tls_child();
    if (argc == 4 && !strcmp(argv[1], "--setid-loader-child"))
        return setid_loader_child((uid_t) atoi(argv[2]), (uid_t) atoi(argv[3]));
    if (argc == 2 && !strcmp(argv[1], "--kill-busy-normal")) {
        test_kill_busy_normal();
        return finish(1);
    }
    if (argc >= 2 && !strncmp(argv[1], "--kill-", 7))
        return kill_child(argc, argv);
    if (argc == 2 && !strcmp(argv[1], "--nvme-raw-child"))
        return nvme_raw_child();
    if (argc == 2 && !strcmp(argv[1], "--sys-log-child"))
        return sys_log_child();
    if (argc == 2 && !strcmp(argv[1], "--sys-log-wrap")) {
        printf("=== RTMux /sys/log Wrap Test ===\n\n[sys_log_wrap]\n");
        test_sys_log_wrap();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--posix-cap-boundary-child"))
        return posix_cap_boundary_child();
    if (argc == 2 && !strcmp(argv[1], "--posix-cap-boundary")) {
        printf("=== RTMux POSIX Capability Boundary Test ===\n\n");
        printf("[posix-cap-boundary]\n");
        test_posix_cap_boundary();
        return finish(0);
    }
    if (argc == 4 && !strcmp(argv[1], "--disconnect-child"))
        return disconnect_child(argv[2], argv[3]);
    if (argc == 3 && !strcmp(argv[1], "--nfds-race-child"))
        return nfds_race_child(!strcmp(argv[2], "grow"));
    if (argc == 5 && !strcmp(argv[1], "--client-gone-child"))
        return client_gone_child(argv[2], argv[3], argv[4]);
    if (argc == 4 && !strcmp(argv[1], "--detach-divert-child"))
        return detach_divert_child(argv[2], argv[3]);
    if (argc == 4 && !strcmp(argv[1], "--remote-pin-service"))
        return remote_pin_service_child(argv[2], argv[3]);
    if (argc == 4 && !strcmp(argv[1], "--client-info-child"))
        return client_info_child(argv[2], argv[3]);
    if (argc == 4 && !strcmp(argv[1], "--client-destroy-child"))
        return client_destroy_child(argv[2], argv[3]);
    if (argc == 4 && !strcmp(argv[1], "--client-loan-child"))
        return client_loan_child(argv[2], argv[3]);
    if (argc == 4 && !strcmp(argv[1], "--long-send-child"))
        return long_send_child(argv[2], argv[3]);
    if (argc == 2 && !strcmp(argv[1], "--phys-victim"))
        return phys_victim_child();
    if (argc == 2 && !strcmp(argv[1], "--phys-nonroot"))
        return phys_nonroot_child();
    if (argc == 4 && !strcmp(argv[1], "--phys-holder"))
        return phys_holder_child(argv[2], argv[3]);
    if (argc == 5 && !strcmp(argv[1], "--notification-clamp"))
        return notification_clamp_child(argv[2], argv[3], argv[4]);
    if (argc == 5 && !strcmp(argv[1], "--notification-flood"))
        return notification_flood_child(argv[2], argv[3], argv[4]);
    if (argc == 2 && !strcmp(argv[1], "--notification-lend-window")) {
        printf("[notification_lend_window]\n");
        if (notification_lend_window() == TC_EXIT_SKIP)
            test_skip("notification_lend_window",
                      "three harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--pending-loan-held")) {
        printf("[pending_loan_held]\n");
        if (pending_loan_held() == TC_EXIT_SKIP)
            test_skip("pending_loan_held",
                      "four harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--send-handoff-window")) {
        printf("[send_handoff_window]\n");
        if (send_handoff_window() == TC_EXIT_SKIP)
            test_skip("send_handoff_window",
                      "three harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--held-loan-move")) {
        held_loan_move();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--send-lend-window")) {
        printf("[send_lend_window]\n");
        if (send_lend_window() == TC_EXIT_SKIP)
            test_skip("send_lend_window",
                      "three harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--thread-create-alloc-failure")) {
        printf("[thread_create_alloc_failure]\n");
        if (thread_create_alloc_failure() == TC_EXIT_SKIP)
            test_skip("thread_create_alloc_failure", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--disconnect-alloc-failure")) {
        printf("[disconnect_under_alloc_failure]\n");
        if (disconnect_under_alloc_failure() == TC_EXIT_SKIP)
            test_skip("disconnect_under_alloc_failure", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--reply-fault")) {
        printf("[reply_fault]\n");
        test_reply_fault();
        return finish(1);
    }
    if (argc == 2 && (!strcmp(argv[1], "--remote-ipc") ||
                      !strcmp(argv[1], "--remote-ipc-ordinary"))) {
        printf("[remote_ipc]\n");
        if (test_remote_ipc(!strcmp(argv[1], "--remote-ipc-ordinary")) == TC_EXIT_SKIP)
            test_skip("remote_ipc", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--rcvid-reuse")) {
        printf("[rcvid_reuse]\n");
        (void) test_rcvid_reuse();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--debug-attach-flags")) {
        printf("[debug_attach_flags]\n");
        test_debug_attach_flags();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--query-object-buffer")) {
        printf("[query_object_buffer]\n");
        /* The debug-inject stage: the child must get its capability. */
        test_query_object_buffer(true);
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--kcall-flag-table")) {
        printf("[kcall_flag_table]\n");
        /* The debug-inject stage: the private rows must run; the public
         * ones run in the capgate suite.
         */
        test_kcall_flag_table_private(true);
        return finish(1);
    }
    if (argc == 4 && !strcmp(argv[1], "--cap-sweep-holder"))
        return cap_sweep_holder(argv[2], argv[3]);
    if (argc == 2 && !strcmp(argv[1], "--cap-sweep")) {
        printf("[cap_sweep]\n");
        if (test_cap_sweep() == TC_EXIT_SKIP)
            test_skip("cap_sweep", "three harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--cap-step")) {
        printf("[cap_step]\n");
        (void) test_cap_step();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--xfer-resume")) {
        printf("[xfer_resume]\n");
        if (test_xfer_resume() == TC_EXIT_SKIP)
            test_skip("xfer_resume", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--slow-reap-kill")) {
        printf("[kill_slow_reap]\n");
        if (test_kill_slow_reap() == TC_EXIT_SKIP)
            test_skip("kill_slow_reap", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--exit-thread-report")) {
        printf("[exit_thread_report]\n");
        if (test_exit_thread_report() == TC_EXIT_SKIP)
            test_skip("exit_thread_report", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--exit-never-dying")) {
        printf("[exit_never_dying]\n");
        if (test_exit_never_dying() == TC_EXIT_SKIP)
            test_skip("exit_never_dying", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--exit-hold-child"))
        return exit_hold_child();
    if (argc == 2 && !strcmp(argv[1], "--exit-unmap-failure")) {
        printf("[exit_unmap_failure]\n");
        if (test_exit_unmap_failure() == TC_EXIT_SKIP)
            test_skip("exit_unmap_failure", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--exit-unmap-child"))
        return exit_unmap_child();
    if (argc == 2 && !strcmp(argv[1], "--slow-reap-child"))
        return slow_reap_child();
    if (argc == 2 && !strcmp(argv[1], "--long-send-destroy")) {
        printf("[long_send_destroy]\n");
        if (test_long_send_destroy() == TC_EXIT_SKIP)
            test_skip("long_send_destroy", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--reply-claim")) {
        printf("[reply_claim]\n");
        if (test_reply_claim() == TC_EXIT_SKIP)
            test_skip("reply_claim", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--sched-set-error")) {
        printf("[sched_set_error_after_lowering]\n");
        if (sched_set_error_after_lowering() == TC_EXIT_SKIP)
            test_skip("sched_set_error_after_lowering", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--execvp-path")) {
        char *args[] = {"true", NULL};
        execvp("true", args);
        return errno;
    }
    if (argc == 3 && !strcmp(argv[1], "--spawn-inherited-fchdir")) {
        posix_spawn_file_actions_t actions;
        if (posix_spawn_file_actions_init(&actions) ||
            posix_spawn_file_actions_addfchdir(&actions, atoi(argv[2])))
            return 1;
        pid_t child;
        char *args[] = {"syscall_testing", "--expect-cwd", "/dev/shmem", NULL};
        int rc = posix_spawn(&child, "/bin/syscall_testing", &actions, NULL, args, NULL);
        posix_spawn_file_actions_destroy(&actions);
        int status;
        return rc || waitpid(child, &status, 0) != child ||
               !WIFEXITED(status) || WEXITSTATUS(status);
    }
    if (argc == 2 && !strcmp(argv[1], "--exec-arg-max-child"))
        return exec_arg_max_child();
    if (argc == 2 && !strcmp(argv[1], "--loader-fault")) {
        printf("=== RTMux Loader Fault Test ===\n\n[loader_fault]\n");
        test_loader_fault();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--spawn-concurrent-arg-max")) {
        test_spawn_concurrent_arg_max();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--spawn-heap-gate")) {
        printf("=== RTMux Spawn Heap Gate Test ===\n\n[spawn_heap_gate]\n");
        test_spawn_heap_gate();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--loader-einval-log")) {
        test_spawn_loader_einval_log();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--sysfs-open-stress")) {
        test_sysfs_open_stress();
        return finish(1);
    }
    /* --proc-wait-stale N: the reap-then-read wait handle case, N times. */
    if (argc == 3 && !strcmp(argv[1], "--proc-wait-stale")) {
        for (int i = atoi(argv[2]); i > 0; i--)
            test_proc_wait_handle_stale_after_reap();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--spawn-arg-max")) {
        test_spawn_arg_max();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--spawn-actions")) {
        test_spawn_actions();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--spawn-contract")) {
        test_spawn_contract();
        return finish(1);
    }
    /* --suite NAME: run one suite of test_suites[] alone, for a focused run. */
    if (argc == 3 && !strcmp(argv[1], "--suite")) {
        for (size_t s = 0; s < sizeof test_suites / sizeof test_suites[0]; s++) {
            if (strcmp(argv[2], test_suites[s].name))
                continue;
            printf("[%s]\n", test_suites[s].name);
            test_suites[s].run();
            return finish(1);
        }
        fprintf(stderr, "syscall_testing: no suite named %s\n", argv[2]);
        return EXIT_FAILURE;
    }
    if (argc == 2 && !strcmp(argv[1], "--runmask-inherit-move")) {
        printf("[runmask_inherit_move]\n");
        runmask_inherit_move();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--prio-busy-return")) {
        printf("[loan_busy_return]\n");
        loan_busy_return();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--prio-loan-context")) {
        printf("[loan_settle_context]\n");
        (void) loan_settle_context();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--sched-set-error-migrate")) {
        printf("[sched_set_error_while_migrating]\n");
        if (sched_set_error_while_migrating() == TC_EXIT_SKIP)
            test_skip("sched_set_error_while_migrating", "needs fault injection and two harts");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--condvar-reacquire-alloc-failure")) {
        printf("[condvar_reacquire_alloc_failure]\n");
        if (condvar_reacquire_alloc_failure() == TC_EXIT_SKIP)
            test_skip("condvar_reacquire_alloc_failure", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--rlimit-kill-stall")) {
        printf("[rlimit_kill_stall]\n");
        test_rlimit_cpu_kill_stall();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--cputime")) {
        printf("[cputime]\n");
        test_cputime();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--sync-path-cost")) {
        sync_path_cost();
        return finish(1);
    }
    if (argc == 3 && !strcmp(argv[1], "--named-sem-timedwait")) {
        printf("[named_sem_timedwait]\n");
        named_sem_timedwait_loop(atoi(argv[2]));
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--mutex-owner-death")) {
        test_mutex_owner_death();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--mutex-waiting-republish")) {
        printf("[mutex_waiting_republish]\n");
        if (mutex_waiting_republish() == TC_EXIT_SKIP)
            test_skip("mutex_waiting_republish", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--cancel-before-block")) {
        test_cancel_before_block();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--block-kill-cancel")) {
        test_block_kill_cancel();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--k65-windows")) {
        if (k65_windows() == TC_EXIT_SKIP)
            test_skip("k65 windows", "four harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--boot-tick-catch-up")) { /* opt-in */
        printf("[boot_tick_catch_up]\n");
        (void) boot_tick_catch_up(); /* says why it skips */
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--dispatch-window")) {
        if (dispatch_window() == TC_EXIT_SKIP)
            test_skip("dispatch window", "three harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--dup-reopen")) {
        if (dup_reopen() == TC_EXIT_SKIP)
            test_skip("dup reopen", "roottask debug windows (CONFIG_DEBUG_INJECT) "
                                    "required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--loader-exit-twice")) {
        if (loader_exit_twice() == TC_EXIT_SKIP)
            test_skip("loader exit twice", "roottask debug windows (CONFIG_DEBUG_INJECT) "
                                           "required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--block-request-race")) {
        if (block_request_race() == TC_EXIT_SKIP)
            test_skip("block request race",
                      "three harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--mutex-handoff-loan")) {
        printf("[mutex_handoff_loan]\n");
        if (mutex_handoff_loan() == TC_EXIT_SKIP)
            test_skip("mutex_handoff_loan", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--mutex-waiting-withdrawn")) {
        printf("[mutex_waiting_withdrawn]\n");
        if (mutex_waiting_withdrawn() == TC_EXIT_SKIP)
            test_skip("mutex_waiting_withdrawn", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--intr-before-switch")) {
        intr_pending_case("intr-before-switch", "before its timer expires");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--intr-after-select")) {
        struct intr_spin spin = {0};
        pthread_t spinner;
        int seen;

        if (sysconf(_SC_NPROCESSORS_ONLN) < 2 || test_pin_mask(2U) != 0) {
            test_skip("intr-after-select", "needs a second hart to pin to");
            return finish(1);
        }

        /* Alone on its hart the waiter usually finds no thread to run; one
         * stolen from another hart is as good.
         */
        intr_pending_case("intr-after-select", "after the selection");
        seen = inject_run("intr-select-seen", NULL, NULL);
        check(seen == 11 || seen == 12, "interrupt was posted after the selection",
              "injection point not reached");

        /* A sibling that has run on this hart is on its run list when the
         * waiter blocks: a thread has been chosen when the interrupt arrives,
         * and has to go back on the list.
         */
        if (pthread_create(&spinner, NULL, intr_spinner, &spin) == 0) {
            for (int i = 0; i < 3000 && !atomic_load(&spin.turns); i++)
                sleep_ms(1);
            intr_pending_case("intr-after-select", "after a thread was chosen");
            char tid[16];

            snprintf(tid, sizeof tid, "%d", (int) spinner);
            seen = inject_run("intr-select-seen", tid, NULL);
            check(atomic_load(&spin.pinned) == 1 && seen == 13,
                  "the sibling had been chosen when the interrupt was posted",
                  "sibling not pinned, not the one chosen, or injection not reached");
            atomic_store(&spin.stop, 1);
            for (int i = 0; i < 300 && !atomic_load(&spin.done); i++)
                sleep_ms(10);
            check(atomic_load(&spin.done) == 1,
                  "thread chosen and put back still runs", "sibling lost");
            if (atomic_load(&spin.done))
                (void) pthread_join(spinner, NULL);
        } else {
            test_fail("intr-after-select fixture", "pthread_create");
        }
        (void) test_pin_mask(~0U);
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--sync-kill-handoff")) {
        if (sync_kill_handoff() == TC_EXIT_SKIP)
            test_skip("sync kill handoff", "three harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--wait-rewait")) {
        printf("[wait_rewait]\n");
        if (wait_rewait() == TC_EXIT_SKIP)
            test_skip("wait_rewait", "two harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--wake-kind")) {
        printf("[wake_kind]\n");
        if (wake_kind_claim() == TC_EXIT_SKIP)
            test_skip("wake_kind", "fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--timer-fire-stale")) {
        printf("[timer_fire_stale]\n");
        if (timer_fire_stale() == TC_EXIT_SKIP)
            test_skip("timer_fire_stale",
                      "three harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--debug-edges")) {
        printf("[debug_edges]\n");
        if (debug_edges() == TC_EXIT_SKIP)
            test_skip("debug_edges", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--stop-continue-window")) {
        printf("[stop_continue_window]\n");
        if (stop_continue_window() == TC_EXIT_SKIP)
            test_skip("stop_continue_window", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--timer-settime-window")) {
        printf("[timer_settime_window]\n");
        if (timer_settime_window() == TC_EXIT_SKIP)
            test_skip("timer_settime_window", "three harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--exit-heir-window")) {
        printf("[exit_heir_window]\n");
        if (exit_heir_window() == TC_EXIT_SKIP)
            test_skip("exit_heir_window", "three harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--exit-flag-window")) {
        printf("[exit_flag_window]\n");
        if (exit_flag_window() == TC_EXIT_SKIP)
            test_skip("exit_flag_window", "three harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--client-gone")) {
        printf("[client_gone]\n");
        if (client_gone() == TC_EXIT_SKIP)
            test_skip("client_gone", "fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--remote-pin")) {
        printf("[remote_pin]\n");
        if (remote_pin_window() == TC_EXIT_SKIP)
            test_skip("remote_pin", "three harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--attach-races")) {
        printf("[attach_races]\n");
        if (attach_races() == TC_EXIT_SKIP)
            test_skip("attach_races",
                      "three harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--attach-souls")) {
        printf("[attach_souls]\n");
        if (attach_souls() == TC_EXIT_SKIP)
            test_skip("attach_souls", "fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--cred-alloc-failure")) {
        printf("[cred_alloc_failure]\n");
        if (cred_alloc_failure() == TC_EXIT_SKIP)
            test_skip("cred_alloc_failure", "root and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--keydata-cap")) {
        printf("[keydata_cap]\n");
        test_keydata_cap_holder();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--conn-teardown-window")) {
        printf("[conn_teardown_window]\n");
        if (conn_teardown_window() == TC_EXIT_SKIP)
            test_skip("conn_teardown_window", "two harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--event-window")) {
        printf("[event_window]\n");
        if (event_window() == TC_EXIT_SKIP)
            test_skip("event_window", "three harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--detach-window")) {
        printf("[detach_window]\n");
        if (detach_window() == TC_EXIT_SKIP)
            test_skip("detach_window", "two harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--timer-exit-scan")) {
        timer_exit_scan();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--exit-counted-window")) {
        printf("[exit_counted_window]\n");
        if (exit_counted_window() == TC_EXIT_SKIP)
            test_skip("exit_counted_window", "three harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--create-window")) {
        printf("[create_window]\n");
        if (create_window() == TC_EXIT_SKIP)
            test_skip("create_window", "three harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--exit-func-window")) {
        printf("[exit_func_window]\n");
        if (exit_func_window() == TC_EXIT_SKIP)
            test_skip("exit_func_window", "three harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--timer-target-lifecycle")) {
        test_timer_target_lifecycle();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--timer-destroy-window")) {
        printf("[timer_destroy_window]\n");
        if (timer_destroy_window() == TC_EXIT_SKIP)
            test_skip("timer_destroy_window", "three harts and fault injection required");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--condvar-interrupt-stale")) {
        printf("[condvar_interrupt_stale]\n");
        if (condvar_interrupt_stale() == TC_EXIT_SKIP)
            test_skip("condvar_interrupt_stale", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--ioserv-lost-reply-unblock")) {
        printf("[ioserv_lost_reply_unblock]\n");
        if (test_ioserv_lost_reply_unblock() == TC_EXIT_SKIP)
            test_skip("ioserv_lost_reply_unblock", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--ioserv-lost-reply")) {
        printf("[ioserv_lost_reply]\n");
        test_ioserv_lost_reply_binding();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--ns-open-deferral")) {
        printf("[ns_open_deferral]\n");
        if (ns_open_deferral() == TC_EXIT_SKIP)
            test_skip("ns_open_deferral", "fault injection unavailable");
        printf("[ns_stat_unlink]\n");
        if (ns_stat_unlink() == TC_EXIT_SKIP)
            test_skip("ns_stat_unlink", "fault injection unavailable");
        printf("[ns_open_detach]\n");
        if (ns_open_detach() == TC_EXIT_SKIP)
            test_skip("ns_open_detach", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--nanosleep-1ns-storm-hog")) {
        printf("[nanosleep_1ns_storm_hog]\n");
        test_nanosleep_1ns_storm_hog();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--nanosleep-1ns-storm")) {
        printf("[nanosleep_1ns_storm]\n");
        test_nanosleep_1ns_storm();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--anon-map-failure")) {
        printf("[anon_map_failure]\n");
        if (anon_map_failure() == TC_EXIT_SKIP)
            test_skip("anon_map_failure", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--fresh-privatizations")) {
        fresh_privatizations();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--cow-privatize-failure")) {
        printf("[cow_privatize_failure]\n");
        if (cow_privatize_failure() == TC_EXIT_SKIP)
            test_skip("cow_privatize_failure", "fault injection unavailable");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--msync-failed-write")) {
        printf("[msync_failed_write]\n");
        test_msync_failed_write();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--pte-partial-map")) {
        printf("[pte_partial_map]\n");
        if (pte_partial_map() == TC_EXIT_SKIP)
            test_skip("pte_partial_map", "fault injection unavailable");
        return finish(1);
    }
    if ((argc == 2 || argc == 3) && !strcmp(argv[1], "--pte-privatize-child"))
        return pte_privatize_child(argc == 3 ? argv[2] : NULL);
    if (argc == 2 && !strcmp(argv[1], "--pte-split-child"))
        return pte_split_child();
    if (argc == 2 && !strcmp(argv[1], "--pte-bad-child"))
        return pte_bad_child(false);
    if (argc == 2 && !strcmp(argv[1], "--pte-bad-child-lead"))
        return pte_bad_child(true);
    if (argc == 2 && !strcmp(argv[1], "--shm-past-end")) {
        printf("[shm_past_end]\n");
        test_shm_past_end();
        return finish(1);
    }
    if (argc == 3 && !strcmp(argv[1], "--shm-past-end-child"))
        return shm_past_end_child(argv[2]);
    if (argc == 2 && !strcmp(argv[1], "--write-undo-touch"))
        return test_write_undo_touch();
    if (argc == 2 && !strcmp(argv[1], "--write-undo")) {
        printf("[write_undo]\n");
        test_failed_shared_map();
        if (test_write_undo() == TC_EXIT_SKIP)
            test_skip("write_undo", "no write window in this roottask");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--file-offset")) {
        printf("[file_offset]\n");
        if (test_file_offset() == TC_EXIT_SKIP)
            test_skip("file_offset", "no file offset window in this roottask");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--sticky-cleaner-window")) {
        printf("[sticky_cleaner_window]\n");
        if (test_sticky_cleaner_window() == TC_EXIT_SKIP)
            test_skip("sticky_cleaner_window", "no cleaner window in this roottask");
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--memcap-contend")) {
        printf("[memcap_contend]\n");
        test_memcap_contend();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--sticky-reload")) {
        printf("[sticky_reload]\n");
        test_sticky_reload();
        return finish(1);
    }
    if (argc == 3 && !strcmp(argv[1], "--msync-fail-child"))
        return msync_fail_child(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--sticky-reload-child"))
        return sticky_reload_child(argv[2]);
    int role = tty_owner_role(argc, argv);
    if (role >= 0)
        return role;
    if (argc == 2 && !strcmp(argv[1], "--pgrp-tty-other"))
        return pgrp_tty_other();
    if (argc == 2 && !strcmp(argv[1], "--pgrp-tty-leave"))
        return pgrp_tty_leave();
    if (argc == 2 && !strcmp(argv[1], "--pgrp-debug-access"))
        return pgrp_debug_access();
    if (argc == 2 && !strcmp(argv[1], "--pgrp-races")) {
        printf("[pgrp_races]\n");
        if (pgrp_races() == TC_EXIT_SKIP)
            test_skip("pgrp_races", "debug window unavailable");
        return finish(1);
    }
    if (argc == 3 && !strcmp(argv[1], "--exec-child"))
        return exec_swap_child(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--xsig-child"))
        return exec_signal_child(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--xsig-chain"))
        return exec_signal_chain(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--xsig-loop"))
        return exec_signal_loop(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--exec-chain"))
        return exec_swap_chain(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--exec-report"))
        return exec_swap_report(argv[2]);
    if (argc == 2 && !strcmp(argv[1], "--pgrp-exec-hold"))
        return pgrp_exec_hold();
    if (argc == 2 && !strcmp(argv[1], "--pgrp-tty-bind"))
        return pgrp_tty_child(0);
    if (argc == 2 && !strcmp(argv[1], "--pgrp-tty-race"))
        return pgrp_tty_child(1);
    if (argc == 3 && !strcmp(argv[1], "--serial-unblock-child"))
        return serial_unblock_child(!strcmp(argv[2], "announce"));
    if (argc == 2 && !strcmp(argv[1], "--ttyname")) {
        char *name = ttyname(STDIN_FILENO);
        if (name)
            puts(name);
        return name ? 0 : 1;
    }
    if ((argc == 2 || argc == 3) && !strcmp(argv[1], "--device-identity")) {
        test_device_identity(argc == 3 ? argv[2] : NULL);
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--console-poll")) {
        printf("=== RTMux Console Poll Test ===\n\n");
        test_console_poll();
        test_tty_session("/dev/text", console_inject);
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--signal-priority")) {
        test_sigthread_prio_stable();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--serial-priority-spinner"))
        return serial_priority_spinner();
    if (argc == 3 && !strcmp(argv[1], "--serial-unblock-driver")) {
        test_serial_unblock_driver(argv[2]);
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--serial-unblock")) {
        printf("=== RTMux Serial Unblock Test ===\n\n");
        test_serial_unblock();
        test_serial_poll();
        test_tty_session("/dev/ser1", serial_inject);
        return finish(1);
    }
    if ((argc == 2 || argc == 3) && !strcmp(argv[1], "--spawn-storm")) {
        /* Optional count of idle processes kept alive across the storm. */
        char *end = NULL;
        unsigned long residents = 0;

        if (argc == 3) {
            errno = 0;
            residents = strtoul(argv[2], &end, 10);
            if (!isdigit((unsigned char) argv[2][0]) || *end || errno ||
                (unsigned) residents != residents) {
                printf("--spawn-storm: bad resident count '%s'\n", argv[2]);
                return EXIT_FAILURE;
            }
        }
        printf("=== RTMux Concurrent Spawn Storm ===\n\n[spawn-storm]\n");
        test_spawn_storm((unsigned) residents);
        return finish(1);
    }
    if ((argc == 2 || argc == 3) && !strcmp(argv[1], "--spawn-ocb-storm")) {
        /* Optional lap count of spawn_concurrent, 6 by default. */
        char *end = NULL;
        unsigned long laps = 6;

        if (argc == 3) {
            errno = 0;
            laps = strtoul(argv[2], &end, 10);
            if (!isdigit((unsigned char) argv[2][0]) || *end || errno || !laps ||
                laps > 1000) {
                printf("--spawn-ocb-storm: bad lap count '%s'\n", argv[2]);
                return EXIT_FAILURE;
            }
        }
        printf("=== RTMux cpiofs OCB Spawn Storm ===\n\n[spawn-ocb-storm]\n");
        test_spawn_ocb_storm((unsigned) laps);
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--trace-negative")) {
        printf("=== RTMux Trace Negative Test ===\n\n[trace-negative]\n");
        test_trace_negative();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--resv-fill")) {
        printf("=== RTMux Reserved Memory Fill ===\n\n[fdt-reserved-memory]\n");
        return resv_fill();
    }
    if (argc == 2 && !strcmp(argv[1], "--fault-recovery")) {
        printf("=== RTMux Fault Recovery Test ===\n\n");
        printf("[fault-recovery]\n");
        test_fault_recovery_subset();
        return finish(0);
    }
    if (argc == 3 && !strcmp(argv[1], "--loader-execvp-child"))
        return loader_execvp_child(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--env-cases"))
        return env_cases_child(atoi(argv[2]));
    if (argc == 3 && !strcmp(argv[1], "--env-expect"))
        return env_expect_child(argv[2]);
    if (argc == 2 && !strcmp(argv[1], "--orphan-exit-mid"))
        return orphan_exit_mid();
    if (argc == 3 && !strcmp(argv[1], "--spawn-echo-child"))
        return spawn_echo_child(argv[2]);
    if (argc >= 2 && !strcmp(argv[1], "--spawn-bigargs-child"))
        return spawn_bigargs_child(argc, argv);
    if (argc == 2 && !strcmp(argv[1], "--spawn-full-fd-child"))
        return spawn_full_fd_child();
    if (argc == 2 && !strcmp(argv[1], "--loader-negative")) {
        printf("=== RTMux Loader Negative Test ===\n\n");
        printf("[loader-negative]\n");
        test_loader_negative_subset();
        return finish(0);
    }
    if (argc == 3 && !strcmp(argv[1], "--connect-gated")) {
        /* Child fixture for test_capgate: a fresh process holding no gating cap
         * must be refused a name-only connect to a gated global channel.
         */
        return capgate_child_connect(argv[2]);
    }
    if (argc == 5 && !strcmp(argv[1], "--capgate-holder")) {
        /* Child fixture for test_capgate: holds a delegated gating cap and
         * checks it is revoked when the parent destroys the channel.
         */
        return capgate_child_holder(argv[2], argv[3], argv[4]);
    }
    if (argc == 6 && !strcmp(argv[1], "--capgate-record")) {
        /* Child fixture for test_capgate: one holder of a gating cap handed to
         * many processes; see test_capgate_holder_record.
         */
        return capgate_child_record(argv[2], argv[3], argv[4], argv[5]);
    }
    if (argc >= 2 && !strcmp(argv[1], "--dup-attack"))
        return capgate_child_dup_attack(argc, argv);
    if (argc == 3 && !strcmp(argv[1], "--dup-replay-child"))
        return capgate_child_dup_replay(argv[2]);
    if (argc == 2 && !strcmp(argv[1], "--keydata-cap-child"))
        return capgate_child_keydata();
    if (argc == 2 && !strcmp(argv[1], "--pa-sizes-cap-child"))
        return capgate_child_pa_sizes();
    if (argc == 2 && !strcmp(argv[1], "--query-buffer-cap-child"))
        return capgate_child_query_buffer();
    if (argc == 3 && !strcmp(argv[1], "--debug-attach-cap-child"))
        return capgate_child_debug_attach(argv[2]);
    if (argc == 2 && !strcmp(argv[1], "--flag-table-cap-child"))
        return capgate_child_flag_table();
    if (argc == 2 && !strcmp(argv[1], "--cond-pi-cycle")) {
        test_cond_reacquire_cycle();
        return finish(0);
    }
    if (argc == 2 && !strcmp(argv[1], "--cond-above-ceiling")) {
        test_cond_reacquire_above_ceiling();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--pi-owner-loans")) {
        test_pi_owned_turnstiles();
        return finish(0);
    }
    if (argc == 2 && !strcmp(argv[1], "--pi-cycle")) {
        test_pi_two_mutex_cycle_detects_deadlock();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--pi-large-pid"))
        return sync_pi_large_pid_child();
    if (argc == 2 && !strcmp(argv[1], "--proc-cap-child")) {
        /* Child fixture for test_proc_cap_spawn: a plain child that exits, so
         * the parent can check it received a process cap in the spawn reply.
         */
        return EXIT_SUCCESS;
    }
    if (argc == 2 && !strcmp(argv[1], "--proc-cap-hold")) {
        /* Child fixture for test_proc_cap_thread_authorized: stay alive on a
         * named semaphore so the parent has a live target to authorize a
         * cross-process thread create against, then exit when released.
         */
        sem_t *ready = sem_open("/proccap-ready", 0);
        sem_t *release = sem_open("/proccap-release", 0);
        if (ready == SEM_FAILED || release == SEM_FAILED)
            return EXIT_FAILURE;
        sem_post(ready);
        sem_wait(release);
        sem_close(ready);
        sem_close(release);
        return EXIT_SUCCESS;
    }
    if (argc == 3 && !strcmp(argv[1], "--expect-fd-closed")) {
        struct _server_info info;
        int fd = atoi(argv[2]);

        return connect_server_info(0, (uint64_t) fd, &info) == fd
                   ? EXIT_FAILURE
                   : EXIT_SUCCESS;
    }
    if (argc == 3 && !strcmp(argv[1], "--expect-fd-readable")) {
        char byte;
        int fd = atoi(argv[2]);

        return read(fd, &byte, 1) == 1 ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (argc == 4 && !strcmp(argv[1], "--expect-fd-readable-closed")) {
        struct _server_info info;
        char byte;
        int rfd = atoi(argv[2]);
        int cfd = atoi(argv[3]);

        return read(rfd, &byte, 1) == 1 &&
                       connect_server_info(0, (uint64_t) cfd, &info) != cfd
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    if (argc == 4 && !strcmp(argv[1], "--expect-inherited-atfd")) {
        struct stat st;
        int dfd = atoi(argv[2]);
        const char *name = argv[3];
        int fd;

        if (fstatat(dfd, name, &st, 0) != 0)
            return EXIT_FAILURE;
        if (faccessat(dfd, name, F_OK, 0) != 0)
            return EXIT_FAILURE;
        fd = openat(dfd, name, O_RDONLY);
        if (fd == -1)
            return EXIT_FAILURE;
        return close(fd) == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (argc == 4 && !strcmp(argv[1], "--selftest-inherited-atfd")) {
        char fdarg[16];
        char *child_argv[] = {
            "syscall_testing",
            "--expect-inherited-atfd",
            fdarg,
            argv[3],
            NULL,
        };
        pid_t pid;
        int status;
        int dfd;
        int rc;

        dfd = open(argv[2], O_RDONLY);
        if (dfd == -1)
            return EXIT_FAILURE;
        (void) snprintf(fdarg, sizeof fdarg, "%d", dfd);
        rc = posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, child_argv,
                         NULL);
        if (rc != EOK) {
            (void) close(dfd);
            return EXIT_FAILURE;
        }
        rc = waitpid(pid, &status, 0) == pid && WIFEXITED(status)
                 ? WEXITSTATUS(status)
                 : EXIT_FAILURE;
        (void) close(dfd);
        return rc;
    }
    if (argc == 4 && !strcmp(argv[1], "--send-forged-pid")) {
        pid_t claimed = (pid_t) atoi(argv[3]);
        int reply = -1;
        int fd = name_open(argv[2], 0);

        if (fd == -1)
            return EXIT_FAILURE;
        if (msg_send(fd, &claimed, sizeof(claimed), &reply, sizeof(reply)) ==
            -1) {
            (void) name_close(fd);
            return EXIT_FAILURE;
        }
        (void) name_close(fd);
        return reply == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (argc == 2 && !strcmp(argv[1], "--fault-sigsegv")) {
        uintptr_t addr = fault_addr_seed;
        volatile uint32_t *bad = (volatile uint32_t *) addr;

        *bad = 0x51525354U;
        return EXIT_FAILURE;
    }
    if ((argc == 2 || (argc == 3 && !strcmp(argv[2], "--quiet"))) &&
        (!strcmp(argv[1], "--fault-main-stack-overflow") ||
         !strcmp(argv[1], "--fault-worker-stack-overflow")))
        return stack_guard_child(!strcmp(argv[1], "--fault-worker-stack-overflow"), argc == 3);
    if (argc == 2 && !strcmp(argv[1], "--fault-abort"))
        abort(); /* the default disposition: the parent must see SIGABRT */
    if (argc == 2 && !strcmp(argv[1], "--fault-illegal")) {
        __asm__ volatile(".4byte 0"); /* all-zero is a reserved, illegal encoding */
        return EXIT_FAILURE;
    }
    if (argc == 3 && !strcmp(argv[1], "--crash-storm") && atoi(argv[2]) > 0)
        return crash_storm(atoi(argv[2]));
    if (argc == 2 && !strcmp(argv[1], "--rt-abuse"))
        return rt_abuse(0);
    if (argc == 3 && !strcmp(argv[1], "--rt-abuse") && !strcmp(argv[2], "--host-audit"))
        return rt_abuse(1);
    if (argc == 2 && !strcmp(argv[1], "--rt-abuse-hog"))
        return rt_abuse_hog();
    if (argc == 2 && !strcmp(argv[1], "--rt-abuse-critical"))
        return rt_abuse_critical();
    if (argc == 2 && !strcmp(argv[1], "--soak-critical"))
        return soak_critical();
    if (argc == 2 && !strcmp(argv[1], "--soak-stale-census"))
        return soak_census_fixture(1) == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
    if (argc == 5 && !strcmp(argv[1], "--rt-abuse-server"))
        return rt_abuse_server(argv[2], argv[3], argv[4]);
    if (argc == 2 && !strcmp(argv[1], "--mprotect-none-restore")) {
        volatile uint32_t *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                                    MAP_ANON | MAP_SHARED, NOFD, 0);

        if (p == MAP_FAILED)
            _exit(41);
        p[0] = 0x9e3779b9U;
        if (mprotect((void *) p, 4096, PROT_NONE) == -1 ||
            mprotect((void *) p, 4096, PROT_READ | PROT_WRITE) == -1)
            _exit(40);
        _exit(p[0] == 0x9e3779b9U ? 0 : 42);
    }
    if (argc == 2 && (!strcmp(argv[1], "--fault-mprotect-ro") ||
                      !strcmp(argv[1], "--mprotect-ro-readable"))) {
        /* Two halves of the page-isolation proof dev-nvme relies on to make its
         * DMA completion queues host-read-only once filled. Both map a page
         * writable with the driver's flags, fill it, and flip it read-only.
         *
         * --mprotect-ro-readable is the positive control: it then reads the
         * page back and exits 0, proving the map, the fill write, the mprotect,
         * and the post-flip read all succeed. The parent requires a clean exit.
         *
         * --fault-mprotect-ro is the negative case: it writes the read-only
         * page, which must fault. Because the positive control proves every
         * step up to the final write succeeds, a SIGSEGV here is attributable
         * to that write and not to an earlier faulting step. A clean exit here
         * (40 mprotect failed, 41 map failed, 43 write not rejected) is a
         * failure.
         */
        int expect_fault = !strcmp(argv[1], "--fault-mprotect-ro");
        volatile uint32_t *p =
            mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_NOCACHE,
                 MAP_ANON | MAP_SHARED, NOFD, 0);
        if (p == MAP_FAILED)
            _exit(41);
        p[0] = 0x9e3779b9U;
        if (mprotect((void *) p, 4096, PROT_READ | PROT_NOCACHE) == -1)
            _exit(40);
        if (!expect_fault)
            _exit(p[0] == 0x9e3779b9U ? 0 : 42);
        p[0] = 0xdeadbeefU; /* read-only now: this store must fault */
        _exit(43);
    }
    if (argc == 3 && !strcmp(argv[1], "--exit-code")) {
        /* _exit terminates immediately with the exact status, bypassing the
         * stdio flush and atexit handlers that exit() would run.
         */
        _exit(atoi(argv[2]));
    }
    if (argc >= 3 && !strcmp(argv[1], "--expect-cwd")) {
        /* argv[2] is the expected cwd; any further arguments are descriptors
         * the file actions must have left open.
         */
        char cwd[PATH_MAX + 1];
        struct stat st;

        if (!getcwd(cwd, sizeof cwd) || strcmp(cwd, argv[2]) != 0)
            return 2;
        for (int i = 3; i < argc; i++) {
            if (fstat(atoi(argv[i]), &st) != 0)
                return 3;
        }
        return EXIT_SUCCESS;
    }
    if (argc == 2 && !strcmp(argv[1], "--expect-setsid")) {
        int fd;

        if (getsid(0) != getpid() || getpgrp() != getpid())
            return 2;
        /* The parent stayed in the old session, which getsid refuses. */
        errno = 0;
        if (getsid(getppid()) != -1 || errno != EPERM)
            return 5;
        /* /dev/tty opens only for a session with a controlling terminal. */
        fd = open("/dev/tty", O_RDWR);
        if (fd != -1) {
            (void) close(fd);
            return 3;
        }
        return errno == ENXIO ? EXIT_SUCCESS : 4;
    }
    if ((argc == 2 || argc == 3) && !strcmp(argv[1], "--session-probe")) {
        /* Report this process's view of its session and group, after joining
         * the group argv[2] if given and otherwise leading its own (setpgid),
         * on one line; then stay alive until stdin reaches EOF, so that the
         * parent can probe it.
         */
        char line[128], c;
        pid_t sid = getsid(0), pg0 = getpgrp();
        int rc, err, n;

        errno = 0;
        rc = setpgid(0, argc == 3 ? (pid_t) atoi(argv[2]) : 0);
        err = rc == 0 ? 0 : errno;
        n = snprintf(line, sizeof line, "sid=%d pg0=%d rc=%d err=%d pg1=%d\n",
                     (int) sid, (int) pg0, rc, err, (int) getpgrp());
        if (n < 0 || write(STDOUT_FILENO, line, (size_t) n) != n)
            return 2;
        while (read(STDIN_FILENO, &c, 1) == 1)
            ;
        return EXIT_SUCCESS;
    }
    if ((argc == 2 || argc == 3) && !strcmp(argv[1], "--loader-share-child"))
        return loader_share_child(argc == 3 ? strtoul(argv[2], NULL, 0) : 0);
    if (argc == 3 && !strcmp(argv[1], "--loader-hold-child"))
        return loader_hold_child(atoi(argv[2]));
    if (argc == 2 && !strcmp(argv[1], "--loader-context-hold")) {
        printf("[loader_context_hold]\n");
        test_loader_context_hold();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--loader-share-gate")) {
        printf("[loader_share_gate]\n");
        test_loader_share_gate();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--loader-context-share")) {
        printf("[loader_context_share]\n");
        test_loader_context_share();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--getsid-hold")) {
        /* Say it is running, then stay alive until stdin reaches EOF. */
        char c;

        if (write(STDOUT_FILENO, "r", 1) != 1)
            return 2;
        while (read(STDIN_FILENO, &c, 1) == 1)
            ;
        return EXIT_SUCCESS;
    }
    if (argc == 2 && !strcmp(argv[1], "--expect-resetids")) {
        return getuid() == geteuid() && getgid() == getegid() ? EXIT_SUCCESS
                                                              : EXIT_FAILURE;
    }
    if (argc == 3 && !strcmp(argv[1], "--flock-hold")) {
        /* Acquire a write lock on bytes [0,100) of argv[2], then block on a
         * named semaphore (reliable, unlike a timed sleep in a spawned child)
         * until the parent has probed the conflict and posts the release, then
         * exit (dropping the lock). "/flock-locked" tells the parent we hold
         * it; "/flock-release" is the parent's go-ahead.
         */
        struct flock fl = {.l_type = F_WRLCK,
                           .l_whence = SEEK_SET,
                           .l_start = 0,
                           .l_len = 100};
        sem_t *locked = sem_open("/flock-locked", O_CREAT, 0600, 0);
        sem_t *release = sem_open("/flock-release", O_CREAT, 0600, 0);
        int fd = open(argv[2], O_RDWR);

        if (fd == -1 || locked == SEM_FAILED || release == SEM_FAILED)
            _exit(2);
        if (fcntl(fd, F_SETLK, &fl) != 0)
            _exit(3);
        (void) sem_post(locked);
        while (sem_wait(release) == -1 && errno == EINTR)
            ;
        _exit(0);
    }
    if (argc == 3 && !strcmp(argv[1], "--flock-setlkw-wait")) {
        /* Block in F_SETLKW on bytes [0,100) of argv[2] until the holder drops
         * it, then post "/flock-acquired" and exit. Proves the server blocks
         * the request (rather than failing it) and later wakes and grants it.
         */
        struct flock fl = {.l_type = F_WRLCK,
                           .l_whence = SEEK_SET,
                           .l_start = 0,
                           .l_len = 100};
        sem_t *acquired = sem_open("/flock-acquired", O_CREAT, 0600, 0);
        int fd = open(argv[2], O_RDWR);

        if (fd == -1 || acquired == SEM_FAILED)
            _exit(2);
        if (fcntl(fd, F_SETLKW, &fl) != 0)
            _exit(3);
        (void) sem_post(acquired);
        _exit(0);
    }
    if (argc == 2 && !strcmp(argv[1], "--munmap-stale-read")) {
        enum { MAP_LEN = 4096 };
        volatile unsigned char *p;
        int fd = open("/dev/zero", O_RDONLY);

        if (fd == -1)
            return EXIT_FAILURE;
        p = mmap(NULL, MAP_LEN, PROT_READ, MAP_SHARED, fd, 0);
        (void) close(fd);
        if (p == MAP_FAILED)
            return EXIT_FAILURE;
        if (munmap((void *) p, MAP_LEN) == -1)
            return EXIT_FAILURE;
        (void) p[0];
        return EXIT_FAILURE;
    }
    if (argc == 2 && !strcmp(argv[1], "--nthr-limit"))
        return posix_nthr_limit_child();
    if (argc == 4 && !strcmp(argv[1], "--pshared-count")) {
        long n = atol(argv[3]);
        int fd = shm_open(argv[2], O_RDWR, 0600);
        struct pshared_region *r;

        if (fd == -1)
            return EXIT_FAILURE;
        r = mmap(NULL, sizeof *r, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        (void) close(fd);
        if (r == MAP_FAILED)
            return EXIT_FAILURE;
        for (long i = 0; i < n; i++) {
            if (pthread_mutex_lock(&r->mtx) != 0) {
                (void) munmap(r, sizeof *r);
                return EXIT_FAILURE;
            }
            r->counter++;
            (void) pthread_mutex_unlock(&r->mtx);
        }
        (void) munmap(r, sizeof *r);
        return EXIT_SUCCESS;
    }
    if (argc == 3 && (!strcmp(argv[1], "--robust-hold") ||
                      !strcmp(argv[1], "--robust-exit") ||
                      !strcmp(argv[1], "--robust-wait"))) {
        /* Lock the robust mutex in shm argv[2] and die holding it:
         * --robust-exit sets state to 1 and exits at once, --robust-hold waits
         * for the parent's SIGKILL (or gives up after 3 s), and --robust-wait
         * takes the lock whether or not the previous owner died (the parent
         * holds it, so this blocks) and exits.
         */
        int fd = shm_open(argv[2], O_RDWR, 0600);
        struct pshared_region *r;
        struct timespec ts = {.tv_sec = 0, .tv_nsec = 10000000};
        int lrc;

        if (fd == -1)
            _exit(2);
        r = mmap(NULL, sizeof *r, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        (void) close(fd);
        if (r == MAP_FAILED)
            _exit(3);
        lrc = pthread_mutex_lock(&r->mtx);
        if (lrc != EOK && lrc != EOWNERDEAD)
            _exit(3);
        if (!strcmp(argv[1], "--robust-wait"))
            _exit(0);
        r->state = 1;
        if (!strcmp(argv[1], "--robust-hold")) {
            for (int i = 0; i < 300; i++)
                (void) nanosleep(&ts, NULL);
        }
        _exit(0);
    }
    if (argc == 3 && !strcmp(argv[1], "--pshared-cond-wait")) {
        int fd = shm_open(argv[2], O_RDWR, 0600);
        struct pshared_region *r;
        struct timespec ts;
        int rc = EXIT_FAILURE;

        if (fd == -1)
            return EXIT_FAILURE;
        r = mmap(NULL, sizeof *r, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        (void) close(fd);
        if (r == MAP_FAILED)
            return EXIT_FAILURE;
        if (clock_gettime(CLOCK_REALTIME, &ts) == 0 &&
            pthread_mutex_lock(&r->mtx) == 0) {
            ts.tv_sec += 5;
            r->state = 1;
            while (r->state == 1 &&
                   pthread_cond_timedwait(&r->cv, &r->mtx, &ts) == 0)
                ;
            if (r->state == 2) {
                r->state = 3;
                rc = EXIT_SUCCESS;
            }
            (void) pthread_mutex_unlock(&r->mtx);
        }
        (void) munmap(r, sizeof *r);
        return rc;
    }
    if (argc == 2 && !strcmp(argv[1], "--pte-kill-under-spawn")) {
        /* a SIGKILL while roottask works for the victim */
        printf("=== RTMux kill of a busy process ===\n\n[kill-busy]\n");
        test_kill_busy();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--stuck-handler-child"))
        return kill_stuck_handler_child();
    if (argc == 2 && !strcmp(argv[1], "--exec-signal")) {
        /* signals sent to a process that is exec'ing */
        printf("=== RTMux signals across exec ===\n\n[exec-signal]\n");
        test_exec_signal();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--busy-map-child"))
        return kill_busy_child();
    if (argc == 2 && !strcmp(argv[1], "--resolve-loop-child"))
        return kill_resolve_child();
    if (argc == 2 && !strcmp(argv[1], "--big-map-child"))
        return kill_map_child();
    if ((argc == 2 || argc == 3) && !strcmp(argv[1], "--slow-file-server"))
        return kill_file_server(argv[2]);
    if (argc == 2 && !strcmp(argv[1], "--file-map-child"))
        return kill_file_map_child();
    if (argc == 2 && !strcmp(argv[1], "--file-map-shared-child"))
        return kill_file_map_shared_child();
    if (argc == 3 && !strcmp(argv[1], "--map-exec-held"))
        return kill_map_exec_held_child(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--map-exec-probe"))
        return kill_map_exec_probe_child(argv[2]);
    if (argc == 2 && !strcmp(argv[1], "--slot-map-child"))
        return kill_slot_map_child();
    if (argc == 2 && !strcmp(argv[1], "--file-map-exec-child"))
        return kill_file_map_exec_child();
    if (argc == 2 && !strcmp(argv[1], "--exec-ack-child"))
        return kill_exec_ack_child();
    if ((argc == 3 || argc == 4) && !strcmp(argv[1], "--peer-map-child"))
        return kill_peer_map_child(argv[2], argc == 4 ? argv[3] : NULL);
    if (argc == 2 && !strcmp(argv[1], "--file-read-kill")) {
        printf("[kill_during_held_file_read]\n");
        test_kill_file_read_hold();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--map-kill")) {
        printf("[kill_during_map]\n");
        test_kill_map();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--thread-loop-child"))
        return kill_thread_loop_child();
    if (argc == 2 && !strcmp(argv[1], "--create-once-child"))
        return kill_create_once_child();
    if (argc == 2 && !strcmp(argv[1], "--version-child"))
        return 0; /* a bare start of this binary, for the spawn timings */
    if (argc == 2 && !strcmp(argv[1], "--spawn-exec-time")) {
        printf("[spawn_exec_time]\n");
        test_spawn_exec_time();
        return 0; /* measurements only: nothing to pass or fail */
    }
    if (argc == 2 && !strcmp(argv[1], "--exec-abandon")) {
        printf("[exec_abandon]\n");
        test_exec_abandon();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--create-kill")) {
        printf("[kill_during_thread_create]\n");
        test_kill_create();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--create-kill-join")) {
        printf("[kill_during_thread_create_join]\n");
        test_kill_create_join();
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--gauges")) { /* opt-in: just the gauge regressions */
        printf("=== RTMux gauge regressions ===\n\n[gauges]\n");
        test_gauges();
        return finish(1);
    }
    if (argc == 3 && !strcmp(argv[1], "--detach-race") && atoi(argv[2]) > 0) { /* opt-in */
        printf("=== RTMux detach-race reproducer ===\n\n[gauges]\n");
        test_detach_race_laps(atoi(argv[2]));
        return finish(1);
    }
    if (argc == 2 && !strcmp(argv[1], "--orphan-send")) { /* opt-in reproducer, see leak.c */
        printf("=== RTMux orphan-send reproducer ===\n\n[gauges]\n");
        test_orphan_send_kill();
        return finish(1);
    }
    if ((argc == 2 || (argc == 4 && !strcmp(argv[2], "--slow-reap"))) &&
        !strcmp(argv[1], "--killspawn")) { /* opt-in: not in test_suites[] */
        if (argc == 4) {
            /* A hold the 100 ms check cannot see, or one the injection
             * refuses (over 10 s), would not exercise the gate.
             */
            char *end;
            unsigned long ms = strtoul(argv[3], &end, 10);

            if (*argv[3] < '0' || *argv[3] > '9' || *end || ms <= 100 ||
                ms > 10000) {
                fprintf(stderr, "--slow-reap takes 101 to 10000 ms, not '%s'\n",
                        argv[3]);
                return 2;
            }
            killspawn_slow_reap_ms = (unsigned) ms;
        }
        printf("=== RTMux Leak Gate (killspawn) ===\n\n[leak]\n");
        test_leak();
        return finish(1);
    }
    if (argc >= 4 && !strcmp(argv[1], "--laps") && atoi(argv[2]) > 0)
        /* The same binary: init runs the disk suite from /usr/bin. */
        return run_mode_laps(strchr(argv[0], '/') ? argv[0] : "/bin/syscall_testing",
                             atoi(argv[2]), argc - 3, argv + 3);
    if (argc == 3 && !strcmp(argv[1], "--laps") && atoi(argv[2]) > 0) {
        printf("=== RTMux Syscall Conformance Test Suite ===\n\n");
        return run_laps(atoi(argv[2]), 0);
    }
    if (argc >= 2 && !strcmp(argv[1], "--soak")) {
        long seconds = argc == 5 ? atol(argv[2]) : -1;
        int laps = argc == 5 ? atoi(argv[3]) : -1, interval = argc == 5 ? atoi(argv[4]) : 0;

        if (seconds >= 0 && laps >= 0 && interval > 0 && (seconds > 0 || laps > 0))
            return soak(seconds, laps, interval);
        /* Not the plain suite below: a soak with no bound would pass without
         * running (init's rtmux.run=soak with neither bound set).
         */
        printf("soak: usage: --soak SECONDS LAPS INTERVAL, SECONDS or LAPS above 0, "
               "INTERVAL above 0\n");
        return EXIT_FAILURE;
    }
    if (argc == 4 && !strcmp(argv[1], "--soak-laps")) { /* the soak's workload (soak.c) */
        printf("=== RTMux Syscall Conformance Test Suite ===\n\n");
        return run_laps(atoi(argv[2]) > 0 ? atoi(argv[2]) : INT_MAX, atol(argv[3]));
    }
    if (argc == 2 && !strcmp(argv[1], "--native-file-io")) {
        printf("=== RTMux Native File I/O Regression ===\n\n");
        test_native_file_io();
        return finish(1);
    }
    printf("=== RTMux Syscall Conformance Test Suite ===\n\n");

    for (i = 0; i < sizeof test_suites / sizeof test_suites[0]; i++) {
        printf("%s[%s]\n", i == 0 ? "" : "\n", test_suites[i].name);
        test_suites[i].run();
    }

    return finish(1);
}
