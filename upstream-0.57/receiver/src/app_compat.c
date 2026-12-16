/* Prospero Receiver App 0.2: three calls the receiver uses that a title's runtime lacks.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <errno.h>
#include <pthread.h>
#include <sys/types.h>
#include <time.h>

static pthread_mutex_t time_lock = PTHREAD_MUTEX_INITIALIZER;

/* the runtime has localtime and gmtime only: one caller at a time, the answer copied out */
struct tm *localtime_r(const time_t *when, struct tm *out) {
    pthread_mutex_lock(&time_lock);
    struct tm *got = localtime(when);
    if (got) *out = *got;
    pthread_mutex_unlock(&time_lock);
    return got ? out : NULL;
}

struct tm *gmtime_r(const time_t *when, struct tm *out) {
    pthread_mutex_lock(&time_lock);
    struct tm *got = gmtime(when);
    if (got) *out = *got;
    pthread_mutex_unlock(&time_lock);
    return got ? out : NULL;
}

/* The PS5's kernel answers ENOSYS to it in the payload receiver too (the receiver's "prealloc"
 * setting, off by default, turns itself off on that); files are reserved by its "reserve" ioctl. */
int posix_fallocate(int fd, off_t offset, off_t length) {
    (void)fd; (void)offset; (void)length;
    return ENOSYS;
}

/* ---- 0.43: calls that jump to address 0 in a title --------------------------------------------------
 * A game title loads libkernel.sprx, not libkernel_sys.sprx. A call that only libkernel_sys has still
 * links (the build links against every stub), and then crashes with SIGSEGV at rip 0 the first time it
 * runs. 0.19 found symlink(), readlink() and link(); 0.42's pkg cleanup called lchflags() and crashed
 * the app as each install finished (2026-11-27). The ones below are the ones this source names: here
 * they answer ENOSYS (or do the job another way), so the app has no such import at all, and
 * check-title-imports.py fails the build if a new one appears. The payload receiver is built without
 * this file and has the real ones. */
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <sys/param.h>
#include <sys/cpuset.h>
#include <sys/mount.h>
#include <sys/stat.h>

int lchflags(const char *path, unsigned long flags) {
    (void)path; (void)flags;
    errno = ENOSYS;
    return -1;
}

int symlink(const char *target, const char *path) {         /* the install helper makes them (playgo_helper_symlink) */
    (void)target; (void)path;
    errno = ENOSYS;
    return -1;
}

ssize_t readlink(const char *restrict path, char *restrict out, size_t size) {
    (void)path; (void)out; (void)size;
    errno = ENOSYS;
    return -1;
}

int getfsstat(struct statfs *out, long size, int flags) {
    (void)out; (void)size; (void)flags;
    errno = ENOSYS;
    return -1;
}

int cpuset_setid(cpuwhich_t which, id_t id, cpusetid_t set) {
    (void)which; (void)id; (void)set;
    errno = ENOSYS;
    return -1;
}

/* a title has _fstatfs only (libkernel.sprx): the folder is opened and asked */
int _fstatfs(int fd, struct statfs *out);
int statfs(const char *path, struct statfs *out) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int rc = _fstatfs(fd, out);
    int err = errno;
    close(fd);
    errno = err;
    return rc;
}
