/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* object_release: two processes map one object, and the second lets go of it
 * while roottask is still inside the first one's munmap.
 *
 * A mapping did not count as a reference on its object, so the first munmap
 * dropped the count to 0 with the second mapping still there, and only then
 * went to see whether the object was to be freed. Held between the two, it came
 * back to an object the second munmap had freed: a double free, on which a
 * CONFIG_DEBUG_INJECT roottask halts. That roottask holds the munmap just after
 * that release (PGRP_WINDOW_OBJECT_DROP), for an object this
 * process made. Run for a shared memory object, freed with its last reference,
 * and for a mapped file, which a cleaner frees later.
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/procmsg.h>
#include <sys/wait.h>
#include <unistd.h>

#include "outcome.h"
#include "test.h"

#define OR_CTL "/object-release-ctl"
#define OR_SHM "/object-release-shm"
#define MC_SHM "/map-close-shm"
/* A file of the boot image, which is there before romfs is mounted, and which
 * is read-only, so that private mappings of a file share one object. No program
 * maps this one.
 */
#define OR_FILE "/boot-manifest.hashes"
#define OR_PAGE ((size_t) 4096)
#define OR_HOLD_MS 1500
#define OR_WAIT_MS 10000

struct or_ctl {
    atomic_int mapped;   /* the child has its mapping, and no descriptor */
    atomic_int go;       /* unmap it */
    atomic_int unmapped; /* the unmap has returned */
};

static int or_size(int fd)
{
    flock_t space = {.l_whence = SEEK_SET, .l_len = (off_t) OR_PAGE};

    return fcntl(fd, F_ALLOCSP, &space);
}

static struct or_ctl *or_map_ctl(int oflag)
{
    int fd = shm_open(OR_CTL, O_RDWR | oflag, 0600);
    void *p;

    if (fd == -1)
        return NULL;
    if (oflag && or_size(fd) == -1) {
        (void) close(fd);
        return NULL;
    }
    p = mmap(NULL, OR_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    (void) close(fd);
    return p == MAP_FAILED ? NULL : p;
}

/* Map a page of the object under test, leaving no descriptor on it. */
static void *or_map(bool file, int oflag)
{
    int fd = file ? open(OR_FILE, O_RDONLY) : shm_open(OR_SHM, O_RDWR | oflag, 0600);
    void *p = MAP_FAILED;

    if (fd == -1)
        return NULL;
    if (!oflag || or_size(fd) == 0)
        p = mmap(NULL, OR_PAGE, PROT_READ, file ? MAP_PRIVATE : MAP_SHARED, fd, 0);
    (void) close(fd);
    return p == MAP_FAILED ? NULL : p;
}

int object_release_child(const char *what)
{
    struct or_ctl *ctl = or_map_ctl(0);
    void *p = or_map(strcmp(what, "file") == 0, 0);

    if (!ctl || !p)
        return 1;
    atomic_store(&ctl->mapped, 1);
    if (!test_wait_flag(&ctl->go, 1, OR_WAIT_MS) || munmap(p, OR_PAGE) != 0)
        return 1;
    atomic_store(&ctl->unmapped, 1);
    return 0;
}

/* Wait until the kstats gauge key is at most want. */
static bool or_kstat_down(const char *key, long want, int ms)
{
    long now = kstats_value(key);

    for (; (now < 0 || now > want) && ms > 0; ms -= 10) {
        sleep_ms(10);
        now = kstats_value(key);
    }
    return now >= 0 && now <= want;
}

static int object_release_case(bool file)
{
    const char *what = file ? "file" : "shm";
    char *argv[] = {"syscall_testing", "--object-release-child", (char *) what, NULL};
    char name[64], detail[96];
    struct or_ctl *ctl;
    pid_t pid = -1;
    void *p = NULL, *again;
    long objects;
    int status = -1, ret = 0;
    bool inside = false, freed = true, done;

    snprintf(name, sizeof name, "object release (%s)", what);
    (void) shm_unlink(OR_CTL);
    (void) shm_unlink(OR_SHM);
    ctl = or_map_ctl(O_CREAT | O_EXCL);

    /* A zombie of the file would keep the creator it had. */
    if (!ctl || (file && !or_kstat_down("mmapfd.zombies", 0, 5000)) ||
        !(p = or_map(file, file ? 0 : O_CREAT | O_EXCL)) ||
        posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) != 0 ||
        !test_wait_flag(&ctl->mapped, 1, OR_WAIT_MS) || (!file && shm_unlink(OR_SHM) != 0)) {
        snprintf(detail, sizeof detail, "fixture: control page %d, zombies %ld, mapped %d, child %d: %s",
                 ctl != NULL, kstats_value("mmapfd.zombies"), p != NULL, (int) pid,
                 strerror(errno));
        test_fail(name, detail);
        goto out;
    }
    if (!test_window_arm(PGRP_WINDOW_OBJECT_DROP, OR_HOLD_MS)) {
        ret = TC_EXIT_SKIP;
        goto out;
    }
    atomic_store(&ctl->go, 1);
    if (!test_window_held(PGRP_WINDOW_OBJECT_DROP, OR_WAIT_MS / 5)) {
        test_fail(name, "the child's munmap never reached the window");
        goto out;
    }

    /* The last mapping goes, and the object with it, inside the hold. */
    objects = kstats_value("mmapfd.objects");
    (void) munmap(p, OR_PAGE);
    p = NULL;
    if (file)
        freed = or_kstat_down("mmapfd.objects", objects - 1, OR_HOLD_MS);
    inside = test_window_arm(PGRP_WINDOW_ACTIVE, PGRP_WINDOW_OBJECT_DROP);
    snprintf(detail, sizeof detail, "file object freed %d, window still open %d", freed, inside);
    check(freed && inside, "object release: the object went inside the held munmap", detail);

    done = test_wait_flag(&ctl->unmapped, 1, OR_WAIT_MS) && test_waitpid(pid, &status) == pid;
    if (done)
        pid = -1;
    again = or_map(file, file ? 0 : O_CREAT | O_EXCL);
    snprintf(detail, sizeof detail, "munmap returned %d, child status %#x, mapped again %d", done,
             (unsigned) status, again != NULL);
    check(done && WIFEXITED(status) && WEXITSTATUS(status) == 0 && again, name, detail);
    if (again)
        (void) munmap(again, OR_PAGE);
out:
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    if (pid != -1) {
        (void) kill(pid, SIGKILL);
        (void) test_waitpid(pid, &status);
    }
    if (p)
        (void) munmap(p, OR_PAGE);
    if (ctl)
        (void) munmap(ctl, OR_PAGE);
    (void) shm_unlink(OR_SHM);
    (void) shm_unlink(OR_CTL);
    return ret;
}

/* Return value: TC_EXIT_SKIP when roottask has no such window, else 0. */
int test_object_release(void)
{
    int ret = object_release_case(false);

    return ret ? ret : object_release_case(true);
}

/* map_close: a MAP of a descriptor while another thread of the caller closes
 * it. roottask found the descriptor's object from its open and only then took a
 * reference on it. Held between the two (PGRP_WINDOW_MAP_FD_OBJECT), the close
 * dropped the open's reference, the last one of an unlinked object, and freed
 * it, and the MAP went on with freed memory: a CONFIG_DEBUG_INJECT roottask
 * halts in object_done. A SIGKILL of a process in its MAP closes the
 * descriptor the same way. The close now waits until the MAP holds the object,
 * so the mapping is made, and the object goes with it.
 */
struct mc_map {
    int fd;
    void *p;
    int err;
};

static void *mc_map_thread(void *arg)
{
    struct mc_map *m = arg;

    m->p = mmap(NULL, OR_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, m->fd, 0);
    m->err = m->p == MAP_FAILED ? errno : 0;
    return NULL;
}

int test_map_close(void)
{
    const char *name = "map_close";
    struct mc_map m = {.fd = -1, .p = MAP_FAILED};
    char detail[128];
    pthread_t t;
    bool inside, used = false;
    int rc, ret = 0;

    (void) shm_unlink(MC_SHM);
    m.fd = shm_open(MC_SHM, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (m.fd == -1 || or_size(m.fd) == -1 || shm_unlink(MC_SHM) != 0) {
        snprintf(detail, sizeof detail, "fixture: fd %d: %s", m.fd, strerror(errno));
        test_fail(name, detail);
        goto out;
    }
    if (!test_window_arm(PGRP_WINDOW_MAP_FD_OBJECT, OR_HOLD_MS)) {
        ret = TC_EXIT_SKIP;
        goto out;
    }
    if (pthread_create(&t, NULL, mc_map_thread, &m) != 0) {
        test_fail(name, "pthread_create failed");
        goto out;
    }
    if (!test_window_held(PGRP_WINDOW_MAP_FD_OBJECT, OR_WAIT_MS / 5)) {
        (void) pthread_join(t, NULL);
        test_fail(name, "the MAP never reached the window");
        goto out;
    }

    /* Sent while the MAP is held: without the MAP's reference, its open's was
     * the object's last, and the close freed it inside the hold.
     */
    inside = test_window_arm(PGRP_WINDOW_ACTIVE, PGRP_WINDOW_MAP_FD_OBJECT);
    rc = close(m.fd);
    m.fd = -1;
    snprintf(detail, sizeof detail, "window open at the close %d, close returned %d: %s", inside, rc,
             rc ? strerror(errno) : "");
    check(inside && rc == 0, "map_close: the descriptor closed during the held MAP", detail);

    (void) pthread_join(t, NULL);
    if (m.p != MAP_FAILED) {
        volatile unsigned char *v = m.p;

        v[0] = 1;
        v[OR_PAGE - 1] = 2;
        used = v[0] == 1 && v[OR_PAGE - 1] == 2 && munmap(m.p, OR_PAGE) == 0;
        m.p = MAP_FAILED;
    }
    snprintf(detail, sizeof detail, "mmap errno %d, page used and unmapped %d", m.err, used);
    check(m.err == 0 && used, name, detail);
out:
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    if (m.p != MAP_FAILED)
        (void) munmap(m.p, OR_PAGE);
    if (m.fd != -1)
        (void) close(m.fd);
    (void) shm_unlink(MC_SHM);
    return ret;
}
