// An LD_PRELOAD library for the swarm rig's daemon. Each change applies only
// when its environment variable asks for it:
//
// - SWARM_SHIM_INLINE_READS=off: syscall(__NR_cachestat, ...) fails with
//   ENOSYS, which is what the daemon sees on Linux before 6.5.
// - SWARM_SHIM_SYNC_ON_CLOSE=1: close() calls fdatasync() first when the
//   descriptor is a regular file open for writing.
// - SWARM_SHIM_WRITE_PACE_BYTES_PER_SECOND=N: each write to a regular file
//   first waits its turn on one clock that the whole process shares, which
//   advances by the write's size over N. Writes go no faster than N bytes a
//   second together, as through a full dirty-page cache onto a slow disk.
// - SWARM_SHIM_IO_DELAY_NANOSECONDS=N: each blocking read or write of a
//   regular file sleeps N first, on its own, so operations in flight at once
//   overlap their delays, as on a network mount. A preadv2() with RWF_NOWAIT
//   does not block, and gets no delay.
//
// With SWARM_SHIM_DIRECTORY set, pacing and delays apply only to files
// beneath that directory.
//
// SWARM_SHIM_COUNTERS names a file that the shim maps and counts into, so
// another process can read the counts while the daemon runs: struct counters
// as native uint64_t, in order.

#define _GNU_SOURCE

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#ifndef __NR_cachestat
#define __NR_cachestat 451
#endif

struct counters {
    uint64_t cachestat_refused;
    uint64_t syncs;
    uint64_t sync_nanoseconds;
    uint64_t paced_writes;
    uint64_t paced_bytes;
    uint64_t pace_wait_nanoseconds;
    uint64_t delayed_calls;
    uint64_t delay_nanoseconds;
};

static struct counters unmapped;
static struct counters* counters = &unmapped;
static int refuse_cachestat;
static int sync_on_close;
static uint64_t pace_bytes_per_second;
static uint64_t delay_nanoseconds;
static char const* directory;
static size_t directory_length;

// When the paced writes so far are done, on CLOCK_MONOTONIC.
static uint64_t pace_clock;

// The next definition of each function the shim replaces, kept once dlsym() finds it.
static void* real_syscall;
static void* real_close;
static void* real_read;
static void* real_readv;
static void* real_pread;
static void* real_pread64;
static void* real_preadv;
static void* real_preadv64;
static void* real_preadv2;
static void* real_preadv64v2;
static void* real_write;
static void* real_writev;
static void* real_pwrite;
static void* real_pwrite64;
static void* real_pwritev;
static void* real_pwritev64;
static void* real_pwritev2;
static void* real_pwritev64v2;

static void* lookup(void** const slot, char const* const name)
{
    void* function = __atomic_load_n(slot, __ATOMIC_RELAXED);
    if (function == NULL) {
        function = dlsym(RTLD_NEXT, name);
        __atomic_store_n(slot, function, __ATOMIC_RELAXED);
    }
    return function;
}

#define REAL(name) ((__typeof__(&name))lookup(&real_##name, #name))

static int is_set(char const* name, char const* value)
{
    char const* const actual = getenv(name);
    return actual != NULL && strcmp(actual, value) == 0;
}

static uint64_t number(char const* name)
{
    char const* const value = getenv(name);
    return value != NULL ? strtoull(value, NULL, 10) : 0;
}

__attribute__((constructor)) static void init(void)
{
    REAL(syscall);
    REAL(close);
    refuse_cachestat = is_set("SWARM_SHIM_INLINE_READS", "off");
    sync_on_close = is_set("SWARM_SHIM_SYNC_ON_CLOSE", "1");
    pace_bytes_per_second = number("SWARM_SHIM_WRITE_PACE_BYTES_PER_SECOND");
    delay_nanoseconds = number("SWARM_SHIM_IO_DELAY_NANOSECONDS");
    directory = getenv("SWARM_SHIM_DIRECTORY");
    if (directory != NULL && *directory == '\0') {
        directory = NULL;
    }
    directory_length = directory != NULL ? strlen(directory) : 0;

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
    REAL(close)(fd);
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

    return REAL(syscall)(number, a, b, c, d, e, f);
}

static int is_written_file(int fd)
{
    int const flags = fcntl(fd, F_GETFL);
    struct stat status;
    return flags != -1 && (flags & O_ACCMODE) != O_RDONLY && fstat(fd, &status) == 0 && S_ISREG(status.st_mode);
}

static uint64_t now_nanoseconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000U + (uint64_t)now.tv_nsec;
}

int close(int fd)
{
    if (sync_on_close && is_written_file(fd)) {
        // close() reports its own errors, not fdatasync()'s.
        int const saved = errno;
        uint64_t const start = now_nanoseconds();
        fdatasync(fd);
        __atomic_fetch_add(&counters->syncs, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&counters->sync_nanoseconds, now_nanoseconds() - start, __ATOMIC_RELAXED);
        errno = saved;
    }

    return REAL(close)(fd);
}

static void sleep_until(uint64_t const nanoseconds)
{
    struct timespec const until = { .tv_sec = (time_t)(nanoseconds / 1000000000U),
                                    .tv_nsec = (long)(nanoseconds % 1000000000U) };
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL) == EINTR) {
    }
}

// Which descriptors are files beneath the directory, by descriptor, device
// and inode, so that a descriptor reused for another file is looked up again.
#define CACHE_SLOTS 1024
struct cached_file {
    int fd;
    dev_t device;
    ino_t inode;
    int inside;
};
static struct cached_file cache[CACHE_SLOTS];
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;

static int is_beneath_directory(int const fd, struct stat const* status)
{
    if (directory == NULL) {
        return 1;
    }

    struct cached_file* const slot = &cache[(unsigned)fd % CACHE_SLOTS];
    pthread_mutex_lock(&cache_lock);
    int const known = slot->fd == fd && slot->device == status->st_dev && slot->inode == status->st_ino;
    int inside = slot->inside;
    pthread_mutex_unlock(&cache_lock);
    if (known) {
        return inside;
    }

    char link[64];
    char path[PATH_MAX];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    ssize_t const length = readlink(link, path, sizeof(path));
    inside = length > (ssize_t)directory_length && strncmp(path, directory, directory_length) == 0 &&
        path[directory_length] == '/';

    pthread_mutex_lock(&cache_lock);
    *slot = (struct cached_file){ .fd = fd, .device = status->st_dev, .inode = status->st_ino, .inside = inside };
    pthread_mutex_unlock(&cache_lock);
    return inside;
}

static int is_shaped_file(int const fd)
{
    struct stat status;
    return fstat(fd, &status) == 0 && S_ISREG(status.st_mode) && is_beneath_directory(fd, &status);
}

// Counts the time slept, which a loaded host stretches past the delay.
static void delay(void)
{
    uint64_t const start = now_nanoseconds();
    sleep_until(start + delay_nanoseconds);
    __atomic_fetch_add(&counters->delayed_calls, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&counters->delay_nanoseconds, now_nanoseconds() - start, __ATOMIC_RELAXED);
}

static void pace(size_t const bytes)
{
    uint64_t const cost = (uint64_t)((double)bytes * 1e9 / (double)pace_bytes_per_second);
    uint64_t const now = now_nanoseconds();
    uint64_t done;
    uint64_t previous = __atomic_load_n(&pace_clock, __ATOMIC_RELAXED);
    do {
        done = (previous > now ? previous : now) + cost;
    } while (!__atomic_compare_exchange_n(&pace_clock, &previous, done, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED));

    sleep_until(done);
    __atomic_fetch_add(&counters->paced_writes, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&counters->paced_bytes, bytes, __ATOMIC_RELAXED);
    __atomic_fetch_add(&counters->pace_wait_nanoseconds, now_nanoseconds() - now, __ATOMIC_RELAXED);
}

static void before_read(int const fd)
{
    if (delay_nanoseconds != 0) {
        int const saved = errno;
        if (is_shaped_file(fd)) {
            delay();
        }
        errno = saved;
    }
}

static void before_write(int const fd, size_t const bytes)
{
    if (delay_nanoseconds != 0 || pace_bytes_per_second != 0) {
        int const saved = errno;
        if (is_shaped_file(fd)) {
            if (pace_bytes_per_second != 0) {
                pace(bytes);
            }
            if (delay_nanoseconds != 0) {
                delay();
            }
        }
        errno = saved;
    }
}

static size_t total(struct iovec const* const iov, int const count)
{
    size_t bytes = 0;
    for (int i = 0; i < count; ++i) {
        bytes += iov[i].iov_len;
    }
    return bytes;
}

ssize_t read(int fd, void* buf, size_t count)
{
    before_read(fd);
    return REAL(read)(fd, buf, count);
}

ssize_t readv(int fd, struct iovec const* iov, int iovcnt)
{
    before_read(fd);
    return REAL(readv)(fd, iov, iovcnt);
}

ssize_t pread(int fd, void* buf, size_t count, off_t offset)
{
    before_read(fd);
    return REAL(pread)(fd, buf, count, offset);
}

ssize_t pread64(int fd, void* buf, size_t count, off64_t offset)
{
    before_read(fd);
    return REAL(pread64)(fd, buf, count, offset);
}

ssize_t preadv(int fd, struct iovec const* iov, int iovcnt, off_t offset)
{
    before_read(fd);
    return REAL(preadv)(fd, iov, iovcnt, offset);
}

ssize_t preadv64(int fd, struct iovec const* iov, int iovcnt, off64_t offset)
{
    before_read(fd);
    return REAL(preadv64)(fd, iov, iovcnt, offset);
}

ssize_t preadv2(int fd, struct iovec const* iov, int iovcnt, off_t offset, int flags)
{
    if ((flags & RWF_NOWAIT) == 0) {
        before_read(fd);
    }
    return REAL(preadv2)(fd, iov, iovcnt, offset, flags);
}

ssize_t preadv64v2(int fd, struct iovec const* iov, int iovcnt, off64_t offset, int flags)
{
    if ((flags & RWF_NOWAIT) == 0) {
        before_read(fd);
    }
    return REAL(preadv64v2)(fd, iov, iovcnt, offset, flags);
}

ssize_t write(int fd, void const* buf, size_t count)
{
    before_write(fd, count);
    return REAL(write)(fd, buf, count);
}

ssize_t writev(int fd, struct iovec const* iov, int iovcnt)
{
    before_write(fd, total(iov, iovcnt));
    return REAL(writev)(fd, iov, iovcnt);
}

ssize_t pwrite(int fd, void const* buf, size_t count, off_t offset)
{
    before_write(fd, count);
    return REAL(pwrite)(fd, buf, count, offset);
}

ssize_t pwrite64(int fd, void const* buf, size_t count, off64_t offset)
{
    before_write(fd, count);
    return REAL(pwrite64)(fd, buf, count, offset);
}

ssize_t pwritev(int fd, struct iovec const* iov, int iovcnt, off_t offset)
{
    before_write(fd, total(iov, iovcnt));
    return REAL(pwritev)(fd, iov, iovcnt, offset);
}

ssize_t pwritev64(int fd, struct iovec const* iov, int iovcnt, off64_t offset)
{
    before_write(fd, total(iov, iovcnt));
    return REAL(pwritev64)(fd, iov, iovcnt, offset);
}

ssize_t pwritev2(int fd, struct iovec const* iov, int iovcnt, off_t offset, int flags)
{
    before_write(fd, total(iov, iovcnt));
    return REAL(pwritev2)(fd, iov, iovcnt, offset, flags);
}

ssize_t pwritev64v2(int fd, struct iovec const* iov, int iovcnt, off64_t offset, int flags)
{
    before_write(fd, total(iov, iovcnt));
    return REAL(pwritev64v2)(fd, iov, iovcnt, offset, flags);
}
