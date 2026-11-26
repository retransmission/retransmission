// An LD_PRELOAD library for the swarm rig's daemon. Each change applies only
// when its environment variable asks for it:
//
// - SWARM_SHIM_INLINE_READS=off: syscall(__NR_cachestat, ...) fails with
//   ENOSYS, which is what the daemon sees on Linux before 6.5.
// - SWARM_SHIM_SYNC_ON_CLOSE=1: close() calls fdatasync() first when the
//   descriptor is a regular file open for writing.
//
// SWARM_SHIM_COUNTERS names a file that the shim maps and counts into, so
// another process can read the counts while the daemon runs: three native
// uint64_t, the cachestat calls refused, the fdatasync() calls made, and the
// nanoseconds those took.

#define _GNU_SOURCE

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef __NR_cachestat
#define __NR_cachestat 451
#endif

struct counters {
    uint64_t cachestat_refused;
    uint64_t syncs;
    uint64_t sync_nanoseconds;
};

static struct counters unmapped;
static struct counters* counters = &unmapped;
static int refuse_cachestat;
static int sync_on_close;

static long (*real_syscall)(long, ...);
static int (*real_close)(int);

static void resolve(void)
{
    if (real_syscall == NULL) {
        real_syscall = (long (*)(long, ...))dlsym(RTLD_NEXT, "syscall");
    }

    if (real_close == NULL) {
        real_close = (int (*)(int))dlsym(RTLD_NEXT, "close");
    }
}

static int is_set(char const* name, char const* value)
{
    char const* const actual = getenv(name);
    return actual != NULL && strcmp(actual, value) == 0;
}

__attribute__((constructor)) static void init(void)
{
    resolve();
    refuse_cachestat = is_set("SWARM_SHIM_INLINE_READS", "off");
    sync_on_close = is_set("SWARM_SHIM_SYNC_ON_CLOSE", "1");

    char const* const path = getenv("SWARM_SHIM_COUNTERS");
    if (path == NULL || *path == '\0') {
        return;
    }

    // Counts that nobody can read would pass for zeros, so fail loudly.
    int const fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0 || ftruncate(fd, sizeof(struct counters)) != 0) {
        perror("swarm shim: SWARM_SHIM_COUNTERS");
        abort();
    }

    void* const mapped = mmap(NULL, sizeof(struct counters), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED) {
        perror("swarm shim: mmap");
        abort();
    }

    // The mapping outlives the descriptor.
    real_close(fd);
    counters = mapped;
}

// glibc's syscall() takes six arguments whatever the call, and so does this.
long syscall(long number, ...)
{
    va_list args;
    va_start(args, number);
    long const a = va_arg(args, long);
    long const b = va_arg(args, long);
    long const c = va_arg(args, long);
    long const d = va_arg(args, long);
    long const e = va_arg(args, long);
    long const f = va_arg(args, long);
    va_end(args);

    if (number == __NR_cachestat && refuse_cachestat) {
        __atomic_fetch_add(&counters->cachestat_refused, 1, __ATOMIC_RELAXED);
        errno = ENOSYS;
        return -1;
    }

    resolve();
    return real_syscall(number, a, b, c, d, e, f);
}

static int is_written_file(int fd)
{
    int const flags = fcntl(fd, F_GETFL);
    struct stat status;
    return flags != -1 && (flags & O_ACCMODE) != O_RDONLY && fstat(fd, &status) == 0 && S_ISREG(status.st_mode);
}

int close(int fd)
{
    if (sync_on_close && is_written_file(fd)) {
        // close() reports its own errors, not fdatasync()'s.
        int const saved = errno;
        struct timespec start;
        struct timespec end;
        clock_gettime(CLOCK_MONOTONIC, &start);
        fdatasync(fd);
        clock_gettime(CLOCK_MONOTONIC, &end);
        int64_t const nanoseconds = (int64_t)(end.tv_sec - start.tv_sec) * 1000000000 + (end.tv_nsec - start.tv_nsec);
        __atomic_fetch_add(&counters->syncs, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&counters->sync_nanoseconds, (uint64_t)nanoseconds, __ATOMIC_RELAXED);
        errno = saved;
    }

    resolve();
    return real_close(fd);
}
