/*
 * fsshim.c - LD_PRELOAD shim for the highlightctx durability scenarios.
 *
 * Built by durability.py with the system C compiler and preloaded into ZNC.
 * It observes, and on request breaks, the module's journal file I/O. It
 * changes nothing unless one of the paths it handles is involved.
 *
 * Environment:
 *   HXSHIM_LOG        File to append events to. Opened on first use, so the
 *                     setpriv wrapper (which runs as root and touches no
 *                     journal) never creates it with the wrong owner.
 *   HXSHIM_MATCH      Substring identifying watched paths. Default
 *                     "moddata/highlightctx" (the module directory itself, so
 *                     directory fsyncs are seen too).
 *   HXSHIM_FAIL_FLAG  While this file exists, write() on a watched fd whose
 *                     path contains HXSHIM_FAIL_MATCH fails with ENOSPC, and
 *                     fsync() on such an fd fails with EIO (so a rewrite with
 *                     nothing to write can be made to fail too).
 *   HXSHIM_FAIL_MATCH Substring selecting which watched files fail. Default
 *                     "highlightctx.journal" (journal and temp file).
 *   HXSHIM_FAIL_MODE  "full" (default): nothing is written. "partial": the
 *                     first half of the buffer is written for real, then the
 *                     call reports ENOSPC, leaving a torn line behind.
 *
 * Log lines (one per call on a watched path):
 *   open <flags-hex> <ret> <path>
 *   write <bytes> <ret> <path>
 *   fsync <ret> <path>
 *   unlink <ret> <path>
 *   rename <ret> <from> <to>
 * Paths of fds are resolved through /proc/self/fd at the time of the call.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define MAXFD 65536
static unsigned char watched[MAXFD];
static int log_fd = -1;

static const char* env_or(const char* name, const char* dflt) {
    const char* v = getenv(name);
    return (v && *v) ? v : dflt;
}

static int is_watched_path(const char* p) {
    return p && strstr(p, env_or("HXSHIM_MATCH", "moddata/highlightctx")) != NULL;
}

static ssize_t (*real_write)(int, const void*, size_t);

static void logline(const char* fmt, ...) {
    const char* path = getenv("HXSHIM_LOG");
    if (!path) return;
    int (*ropen)(const char*, int, ...) = (int (*)(const char*, int, ...))dlsym(RTLD_NEXT, "open");
    if (!real_write) real_write = (ssize_t(*)(int, const void*, size_t))dlsym(RTLD_NEXT, "write");
    if (log_fd < 0) {
        log_fd = ropen(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (log_fd < 0) return;
    }
    char buf[8192];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof buf - 2) n = (int)sizeof buf - 2;
    buf[n++] = '\n';
    int saved = errno;
    real_write(log_fd, buf, (size_t)n);
    errno = saved;
}

static void fd_path(int fd, char* out, size_t cap) {
    char link[64];
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, out, cap - 1);
    if (n < 0) n = 0;
    out[n] = '\0';
}

static int after_open(int ret, int flags, const char* path) {
    if (is_watched_path(path)) {
        int saved = errno;
        logline("open %x %d %s", flags, ret, path);
        if (ret >= 0 && ret < MAXFD) watched[ret] = 1;
        errno = saved;
    }
    return ret;
}

#define OPEN_WRAPPER(name)                                                      \
    int name(const char* path, int flags, ...) {                                \
        static int (*real)(const char*, int, ...);                              \
        if (!real) real = (int (*)(const char*, int, ...))dlsym(RTLD_NEXT, #name); \
        mode_t mode = 0;                                                        \
        if (flags & (O_CREAT | O_TMPFILE)) {                                    \
            va_list ap;                                                         \
            va_start(ap, flags);                                                \
            mode = (mode_t)va_arg(ap, int);                                     \
            va_end(ap);                                                         \
        }                                                                       \
        return after_open(real(path, flags, mode), flags, path);                \
    }
OPEN_WRAPPER(open)
OPEN_WRAPPER(open64)

#define OPENAT_WRAPPER(name)                                                    \
    int name(int dirfd, const char* path, int flags, ...) {                     \
        static int (*real)(int, const char*, int, ...);                         \
        if (!real) real = (int (*)(int, const char*, int, ...))dlsym(RTLD_NEXT, #name); \
        mode_t mode = 0;                                                        \
        if (flags & (O_CREAT | O_TMPFILE)) {                                    \
            va_list ap;                                                         \
            va_start(ap, flags);                                                \
            mode = (mode_t)va_arg(ap, int);                                     \
            va_end(ap);                                                         \
        }                                                                       \
        return after_open(real(dirfd, path, flags, mode), flags, path);         \
    }
OPENAT_WRAPPER(openat)
OPENAT_WRAPPER(openat64)

int close(int fd) {
    static int (*real)(int);
    if (!real) real = (int (*)(int))dlsym(RTLD_NEXT, "close");
    if (fd >= 0 && fd < MAXFD) watched[fd] = 0;
    return real(fd);
}

static int failing_now(const char* path) {
    const char* flag = getenv("HXSHIM_FAIL_FLAG");
    if (!flag) return 0;
    if (!strstr(path, env_or("HXSHIM_FAIL_MATCH", "highlightctx.journal"))) return 0;
    struct stat st;
    return stat(flag, &st) == 0;
}

ssize_t write(int fd, const void* buf, size_t count) {
    if (!real_write) real_write = (ssize_t(*)(int, const void*, size_t))dlsym(RTLD_NEXT, "write");
    if (fd < 0 || fd >= MAXFD || !watched[fd]) return real_write(fd, buf, count);
    char path[4096];
    fd_path(fd, path, sizeof path);
    if (failing_now(path)) {
        if (strcmp(env_or("HXSHIM_FAIL_MODE", "full"), "partial") == 0 && count > 1) {
            real_write(fd, buf, count / 2);
        }
        logline("write %zu -1 %s", count, path);
        errno = ENOSPC;
        return -1;
    }
    ssize_t r = real_write(fd, buf, count);
    int saved = errno;
    logline("write %zu %zd %s", count, r, path);
    errno = saved;
    return r;
}

int fsync(int fd) {
    static int (*real)(int);
    if (!real) real = (int (*)(int))dlsym(RTLD_NEXT, "fsync");
    char path[4096];
    fd_path(fd, path, sizeof path);
    if (fd >= 0 && fd < MAXFD && watched[fd] && failing_now(path)) {
        logline("fsync -1 %s", path);
        errno = EIO;
        return -1;
    }
    int r = real(fd);
    int saved = errno;
    if (is_watched_path(path) || (fd >= 0 && fd < MAXFD && watched[fd])) logline("fsync %d %s", r, path);
    errno = saved;
    return r;
}

int unlink(const char* path) {
    static int (*real)(const char*);
    if (!real) real = (int (*)(const char*))dlsym(RTLD_NEXT, "unlink");
    int r = real(path);
    int saved = errno;
    if (is_watched_path(path)) logline("unlink %d %s", r, path);
    errno = saved;
    return r;
}

int rename(const char* from, const char* to) {
    static int (*real)(const char*, const char*);
    if (!real) real = (int (*)(const char*, const char*))dlsym(RTLD_NEXT, "rename");
    int r = real(from, to);
    int saved = errno;
    if (is_watched_path(from) || is_watched_path(to)) logline("rename %d %s %s", r, from, to);
    errno = saved;
    return r;
}
