/*
 * FakeLinux path redirect (LD_PRELOAD).
 *
 * Termux packages are built for the prefix /data/data/com.termux/files/usr and
 * hard-code it. FakeLinux unpacks them into its own app sandbox, so every
 * process in the desktop preloads this library, which rewrites path arguments
 * before they reach libc:
 *
 *   /data/data/com.termux/files/usr/tmp/...  ->  $TMPDIR/...
 *   /data/data/com.termux/files/usr/...      ->  <prefix>/...
 *   /data/data/com.termux/...                ->  <app data dir>/...
 *   data/data/com.termux/...  (relative, cwd-based, as dpkg uses it) -> same
 *   /usr/...                                 ->  <prefix>/...
 *   /bin, /lib, /etc, /var/...               ->  <prefix>/bin, /lib, /etc, /var/...
 *   /tmp/...                                 ->  $TMPDIR/...
 *
 * The prefix comes from this library's own location (<prefix>/lib/libsocket_hook.so), so
 * one build works for every Android user and work profile. FAKELINUX_PREFIX
 * overrides it; NEW_PREFIX is the last fallback.
 *
 * exec*() and posix_spawn*() also resolve "#!" lines, because the kernel reads
 * the interpreter path itself and never sees the redirect.
 *
 * Copyright (C) 2026 PiercingXX. GPL-3.0-only.
 */
#define _GNU_SOURCE
/* FORTIFY turns open() and friends into inline wrappers that this file redefines. */
#undef _FORTIFY_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <pthread.h>
#include <spawn.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/vfs.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <utime.h>

#ifdef __ANDROID__
#include <android/log.h>
#define HOOK_LOG(...) __android_log_print(ANDROID_LOG_WARN, "FakeLinuxHook", __VA_ARGS__)
#else
#define HOOK_LOG(...) ((void)0)
#endif

#ifndef NEW_PREFIX
#define NEW_PREFIX "/data/user/0/com.piercingxx.linux/files/usr"
#endif

#define HOOK_EXPORT __attribute__((visibility("default")))

extern char **environ;

/* Termux's app data dir, with and without the leading slash. */
static const char TERMUX_BASE[] = "/data/data/com.termux";
#define TERMUX_BASE_LEN (sizeof(TERMUX_BASE) - 1)
static const char TERMUX_USR[] = "/files/usr";
#define TERMUX_USR_LEN (sizeof(TERMUX_USR) - 1)

static char g_prefix[PATH_MAX];  /* <app data>/files/usr */
static char g_files[PATH_MAX];   /* <app data>/files */
static char g_appdata[PATH_MAX]; /* /data/user/N/<package> */
static size_t g_appdata_len;

/* ── Real libc entry points ─────────────────────────────────────────────── */

#define DECLARE_REAL(ret, name, ...) static ret (*real_##name)(__VA_ARGS__)

DECLARE_REAL(int, connect, int, const struct sockaddr *, socklen_t);
DECLARE_REAL(int, bind, int, const struct sockaddr *, socklen_t);
DECLARE_REAL(int, open, const char *, int, ...);
DECLARE_REAL(int, open64, const char *, int, ...);
DECLARE_REAL(int, __open_2, const char *, int);
DECLARE_REAL(int, openat, int, const char *, int, ...);
DECLARE_REAL(int, openat64, int, const char *, int, ...);
DECLARE_REAL(int, __openat_2, int, const char *, int);
DECLARE_REAL(int, __open64_2, const char *, int);
DECLARE_REAL(int, __openat64_2, int, const char *, int);
DECLARE_REAL(int, creat, const char *, mode_t);
DECLARE_REAL(FILE *, fopen, const char *, const char *);
DECLARE_REAL(FILE *, fopen64, const char *, const char *);
DECLARE_REAL(FILE *, freopen, const char *, const char *, FILE *);
DECLARE_REAL(int, stat, const char *, struct stat *);
DECLARE_REAL(int, stat64, const char *, struct stat64 *);
DECLARE_REAL(int, lstat, const char *, struct stat *);
DECLARE_REAL(int, lstat64, const char *, struct stat64 *);
DECLARE_REAL(int, fstatat, int, const char *, struct stat *, int);
DECLARE_REAL(int, fstatat64, int, const char *, struct stat64 *, int);
/* statx is declared only for newer API levels / glibc; use an untyped buffer. */
DECLARE_REAL(int, statx, int, const char *, int, unsigned int, void *);
DECLARE_REAL(int, statfs, const char *, struct statfs *);
DECLARE_REAL(int, statvfs, const char *, struct statvfs *);
DECLARE_REAL(int, access, const char *, int);
DECLARE_REAL(int, faccessat, int, const char *, int, int);
DECLARE_REAL(int, mkdir, const char *, mode_t);
DECLARE_REAL(int, mkdirat, int, const char *, mode_t);
DECLARE_REAL(int, chdir, const char *);
DECLARE_REAL(DIR *, opendir, const char *);
DECLARE_REAL(int, scandir, const char *, struct dirent ***,
             int (*)(const struct dirent *),
             int (*)(const struct dirent **, const struct dirent **));
DECLARE_REAL(int, nftw, const char *,
             int (*)(const char *, const struct stat *, int, struct FTW *), int, int);
DECLARE_REAL(int, ftw, const char *, int (*)(const char *, const struct stat *, int), int);
DECLARE_REAL(char *, realpath, const char *, char *);
DECLARE_REAL(char *, __realpath_chk, const char *, char *, size_t);
DECLARE_REAL(int, chmod, const char *, mode_t);
DECLARE_REAL(int, fchmodat, int, const char *, mode_t, int);
DECLARE_REAL(int, chown, const char *, uid_t, gid_t);
DECLARE_REAL(int, lchown, const char *, uid_t, gid_t);
DECLARE_REAL(int, fchownat, int, const char *, uid_t, gid_t, int);
DECLARE_REAL(int, truncate, const char *, off_t);
DECLARE_REAL(int, unlink, const char *);
DECLARE_REAL(int, unlinkat, int, const char *, int);
DECLARE_REAL(int, rmdir, const char *);
DECLARE_REAL(int, rename, const char *, const char *);
DECLARE_REAL(int, renameat, int, const char *, int, const char *);
DECLARE_REAL(ssize_t, readlink, const char *, char *, size_t);
DECLARE_REAL(ssize_t, readlinkat, int, const char *, char *, size_t);
DECLARE_REAL(ssize_t, __readlink_chk, const char *, char *, size_t, size_t);
DECLARE_REAL(ssize_t, __readlinkat_chk, int, const char *, char *, size_t, size_t);
DECLARE_REAL(int, symlink, const char *, const char *);
DECLARE_REAL(int, symlinkat, const char *, int, const char *);
DECLARE_REAL(int, link, const char *, const char *);
DECLARE_REAL(int, linkat, int, const char *, int, const char *, int);
DECLARE_REAL(int, utime, const char *, const struct utimbuf *);
DECLARE_REAL(int, utimensat, int, const char *, const struct timespec *, int);
DECLARE_REAL(int, utimes, const char *, const struct timeval *);
DECLARE_REAL(int, lutimes, const char *, const struct timeval *);
DECLARE_REAL(int, mknod, const char *, mode_t, dev_t);
DECLARE_REAL(int, mknodat, int, const char *, mode_t, dev_t);
DECLARE_REAL(int, mkfifo, const char *, mode_t);
DECLARE_REAL(int, mkfifoat, int, const char *, mode_t);
DECLARE_REAL(int, mkstemp, char *);
DECLARE_REAL(int, mkostemp, char *, int);
DECLARE_REAL(char *, mkdtemp, char *);
DECLARE_REAL(ssize_t, getxattr, const char *, const char *, void *, size_t);
DECLARE_REAL(ssize_t, lgetxattr, const char *, const char *, void *, size_t);
DECLARE_REAL(int, setxattr, const char *, const char *, const void *, size_t, int);
DECLARE_REAL(int, lsetxattr, const char *, const char *, const void *, size_t, int);
DECLARE_REAL(ssize_t, listxattr, const char *, char *, size_t);
DECLARE_REAL(ssize_t, llistxattr, const char *, char *, size_t);
DECLARE_REAL(int, removexattr, const char *, const char *);
DECLARE_REAL(int, lremovexattr, const char *, const char *);
DECLARE_REAL(int, execve, const char *, char *const[], char *const[]);
DECLARE_REAL(int, posix_spawn, pid_t *, const char *, const posix_spawn_file_actions_t *,
             const posix_spawnattr_t *, char *const[], char *const[]);
DECLARE_REAL(void *, dlopen, const char *, int);

static pthread_once_t g_once = PTHREAD_ONCE_INIT;

/* snprintf that reports truncation; callers treat a truncated path as unusable. */
static int format_path(char *out, size_t size, const char *a, const char *b) {
    int n = snprintf(out, size, "%s%s", a, b);
    if (n < 0 || (size_t)n >= size) {
        out[0] = '\0';
        return 0;
    }
    return 1;
}

static void parent_dir(const char *path, char *out, size_t size) {
    snprintf(out, size, "%s", path);
    char *slash = strrchr(out, '/');
    if (slash && slash != out) *slash = '\0';
}

/* <prefix>/lib/libsocket_hook.so -> <prefix>; empty when not laid out like that. */
static void prefix_from_library(char *out, size_t size) {
    out[0] = '\0';
    Dl_info info;
    if (!dladdr((void *)&prefix_from_library, &info) || !info.dli_fname) return;
    const char *path = info.dli_fname;
    if (path[0] != '/') return;
    const char *base = strrchr(path, '/');
    if (!base || base - path < 4 || strncmp(base - 4, "/lib", 4) != 0) return;
    size_t len = (size_t)(base - 4 - path);
    if (len == 0 || len >= size) return;
    memcpy(out, path, len);
    out[len] = '\0';
}

static void init_hook_once(void) {
    const char *env = getenv("FAKELINUX_PREFIX");
    if (env && env[0] == '/') {
        snprintf(g_prefix, sizeof(g_prefix), "%s", env);
    } else {
        prefix_from_library(g_prefix, sizeof(g_prefix));
        if (!g_prefix[0]) snprintf(g_prefix, sizeof(g_prefix), "%s", NEW_PREFIX);
    }
    size_t len = strlen(g_prefix);
    while (len > 1 && g_prefix[len - 1] == '/') g_prefix[--len] = '\0';
    parent_dir(g_prefix, g_files, sizeof(g_files));
    parent_dir(g_files, g_appdata, sizeof(g_appdata));
    g_appdata_len = strlen(g_appdata);

#define RESOLVE(name) real_##name = dlsym(RTLD_NEXT, #name)
    RESOLVE(connect); RESOLVE(bind);
    RESOLVE(open); RESOLVE(open64); RESOLVE(__open_2);
    RESOLVE(openat); RESOLVE(openat64); RESOLVE(__openat_2); RESOLVE(creat);
    RESOLVE(__open64_2); RESOLVE(__openat64_2);
    RESOLVE(fopen); RESOLVE(fopen64); RESOLVE(freopen);
    RESOLVE(stat); RESOLVE(stat64); RESOLVE(lstat); RESOLVE(lstat64);
    RESOLVE(fstatat); RESOLVE(fstatat64); RESOLVE(statx); RESOLVE(statfs); RESOLVE(statvfs);
    RESOLVE(access); RESOLVE(faccessat);
    RESOLVE(mkdir); RESOLVE(mkdirat); RESOLVE(chdir);
    RESOLVE(opendir); RESOLVE(scandir); RESOLVE(nftw); RESOLVE(ftw);
    RESOLVE(realpath); RESOLVE(__realpath_chk);
    RESOLVE(chmod); RESOLVE(fchmodat); RESOLVE(chown); RESOLVE(lchown); RESOLVE(fchownat);
    RESOLVE(truncate); RESOLVE(unlink); RESOLVE(unlinkat); RESOLVE(rmdir);
    RESOLVE(rename); RESOLVE(renameat);
    RESOLVE(readlink); RESOLVE(readlinkat); RESOLVE(__readlink_chk); RESOLVE(__readlinkat_chk);
    RESOLVE(symlink); RESOLVE(symlinkat); RESOLVE(link); RESOLVE(linkat);
    RESOLVE(utime); RESOLVE(utimensat); RESOLVE(utimes); RESOLVE(lutimes);
    RESOLVE(mknod); RESOLVE(mknodat); RESOLVE(mkfifo); RESOLVE(mkfifoat);
    RESOLVE(mkstemp); RESOLVE(mkostemp); RESOLVE(mkdtemp);
    RESOLVE(getxattr); RESOLVE(lgetxattr); RESOLVE(setxattr); RESOLVE(lsetxattr);
    RESOLVE(listxattr); RESOLVE(llistxattr); RESOLVE(removexattr); RESOLVE(lremovexattr);
    RESOLVE(execve); RESOLVE(posix_spawn);
    RESOLVE(dlopen);
#undef RESOLVE
}

static inline void setup(void) {
    pthread_once(&g_once, init_hook_once);
}

__attribute__((constructor)) static void init_hook(void) {
    setup();
}

/* Fails the call cleanly when libc lacks the symbol instead of jumping to NULL. */
#define NEED(name, fail)        \
    do {                        \
        setup();                \
        if (!real_##name) {     \
            errno = ENOSYS;     \
            return fail;        \
        }                       \
    } while (0)

/* ── Path mapping ───────────────────────────────────────────────────────── */

/* Rest of `path` after the directory `dir` (whole components only), or NULL. */
static const char *after_dir(const char *path, const char *dir, size_t dir_len) {
    if (strncmp(path, dir, dir_len) != 0) return NULL;
    char next = path[dir_len];
    return (next == '/' || next == '\0') ? path + dir_len : NULL;
}

static const char *tmp_dir(void) {
    const char *tmp = getenv("TMPDIR");
    /* A TMPDIR that is itself a redirected location would map onto itself. */
    if (tmp && tmp[0] == '/' && !after_dir(tmp, TERMUX_BASE, TERMUX_BASE_LEN) &&
        !after_dir(tmp, "/tmp", 4)) {
        return tmp;
    }
    static char fallback[PATH_MAX];
    if (!fallback[0]) format_path(fallback, sizeof(fallback), g_files, "/tmp");
    return fallback;
}

static const char *join(char *out, size_t size, const char *a, const char *b, const char *c,
                        const char *original) {
    int n = snprintf(out, size, "%s%s%s", a, b, c);
    if (n < 0 || (size_t)n >= size) {
        HOOK_LOG("redirected path too long, left unchanged: %s", original);
        return original;
    }
    return out;
}

/* `rest` is what follows "/data/data/com.termux" in `original`. */
static const char *map_termux_rest(const char *rest, const char *original, char *out,
                                   size_t size) {
    const char *usr = after_dir(rest, TERMUX_USR, TERMUX_USR_LEN);
    if (usr) {
        const char *tmp = after_dir(usr, "/tmp", 4);
        if (tmp) return join(out, size, tmp_dir(), tmp, "", original);
        return join(out, size, g_prefix, usr, "", original);
    }
    return join(out, size, g_appdata, rest, "", original);
}

enum { MAP_ALL = 0, MAP_TERMUX_ONLY = 1 };

/*
 * Returns `path` itself, or `out` holding the redirected path.
 * relative_ok: also map a relative "data/data/com.termux/..." against the cwd
 * (dpkg works with cwd = /). Only valid for cwd-relative calls.
 */
static const char *map_path_ex(const char *path, int relative_ok, int mode, char *out,
                               size_t size) {
    if (!path || !path[0]) return path;
    setup();

    if (path[0] != '/') {
        if (!relative_ok) return path;
        const char *p = path;
        while (p[0] == '.' && p[1] == '/') p += 2;
        const char *rest = after_dir(p, TERMUX_BASE + 1, TERMUX_BASE_LEN - 1);
        return rest ? map_termux_rest(rest, path, out, size) : path;
    }

    /* Already inside our sandbox: never map twice. */
    if (g_appdata_len > 1 && after_dir(path, g_appdata, g_appdata_len)) return path;

    const char *rest = after_dir(path, TERMUX_BASE, TERMUX_BASE_LEN);
    if (rest) return map_termux_rest(rest, path, out, size);

    if (mode == MAP_TERMUX_ONLY) return path;

    if ((rest = after_dir(path, "/usr", 4))) return join(out, size, g_prefix, rest, "", path);
    if ((rest = after_dir(path, "/tmp", 4))) return join(out, size, tmp_dir(), rest, "", path);
    static const char *const fhs[] = {"/bin", "/lib", "/etc", "/var"};
    for (size_t i = 0; i < sizeof(fhs) / sizeof(fhs[0]); i++) {
        if ((rest = after_dir(path, fhs[i], 4))) {
            return join(out, size, g_prefix, fhs[i], rest, path);
        }
    }
    return path;
}

/*
 * Diagnostic entry point: what the hook does to `path`. Used by the host tests
 * and handy from a debugger. Returns `path` or `out`.
 */
HOOK_EXPORT const char *fakelinux_map_path(const char *path, char *out, size_t size) {
    return map_path_ex(path, 1, MAP_ALL, out, size);
}

#define MAP(p, buf) map_path_ex((p), 1, MAP_ALL, (buf), sizeof(buf))
/* Absolute paths ignore dirfd, so they are always mapped; relative ones only for AT_FDCWD. */
#define MAP_AT(fd, p, buf) map_path_ex((p), (fd) == AT_FDCWD, MAP_ALL, (buf), sizeof(buf))

/* ── Sockets ────────────────────────────────────────────────────────────── */

static const struct sockaddr *map_unix_addr(const struct sockaddr *addr, socklen_t *len,
                                            struct sockaddr_un *out) {
    if (!addr || addr->sa_family != AF_UNIX || *len <= offsetof(struct sockaddr_un, sun_path)) {
        return addr;
    }
    const struct sockaddr_un *un = (const struct sockaddr_un *)addr;
    if (un->sun_path[0] == '\0') return addr; /* abstract namespace */
    size_t path_len = *len - offsetof(struct sockaddr_un, sun_path);
    if (path_len > sizeof(un->sun_path)) path_len = sizeof(un->sun_path);

    char path[sizeof(un->sun_path) + 1];
    memcpy(path, un->sun_path, path_len);
    path[path_len] = '\0';

    char buf[PATH_MAX];
    const char *mapped = map_path_ex(path, 1, MAP_ALL, buf, sizeof(buf));
    if (mapped == path) return addr;
    size_t mapped_len = strlen(mapped);
    if (mapped_len >= sizeof(out->sun_path)) {
        HOOK_LOG("socket path too long after redirect: %s", mapped);
        return addr;
    }
    memset(out, 0, sizeof(*out));
    out->sun_family = AF_UNIX;
    memcpy(out->sun_path, mapped, mapped_len + 1);
    *len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + mapped_len + 1);
    return (const struct sockaddr *)out;
}

HOOK_EXPORT int connect(int sockfd, const struct sockaddr *addr, socklen_t addrlen) {
    NEED(connect, -1);
    struct sockaddr_un un;
    addr = map_unix_addr(addr, &addrlen, &un);
    return real_connect(sockfd, addr, addrlen);
}

HOOK_EXPORT int bind(int sockfd, const struct sockaddr *addr, socklen_t addrlen) {
    NEED(bind, -1);
    struct sockaddr_un un;
    addr = map_unix_addr(addr, &addrlen, &un);
    return real_bind(sockfd, addr, addrlen);
}

/* ── open / stat family ─────────────────────────────────────────────────── */

static int needs_mode(int flags) {
#ifdef O_TMPFILE
    if ((flags & O_TMPFILE) == O_TMPFILE) return 1;
#endif
    return (flags & O_CREAT) != 0;
}

#define READ_MODE(flags, mode)                    \
    mode_t mode = 0;                              \
    if (needs_mode(flags)) {                      \
        va_list args_;                            \
        va_start(args_, flags);                   \
        mode = (mode_t)va_arg(args_, int);        \
        va_end(args_);                            \
    }

HOOK_EXPORT int open(const char *pathname, int flags, ...) {
    NEED(open, -1);
    READ_MODE(flags, mode);
    char buf[PATH_MAX];
    return real_open(MAP(pathname, buf), flags, mode);
}

HOOK_EXPORT int open64(const char *pathname, int flags, ...) {
    setup();
    READ_MODE(flags, mode);
    char buf[PATH_MAX];
    const char *p = MAP(pathname, buf);
    if (real_open64) return real_open64(p, flags, mode);
    if (real_open) return real_open(p, flags, mode);
    errno = ENOSYS;
    return -1;
}

/* FORTIFY_SOURCE builds call these instead of open()/openat(). */
HOOK_EXPORT int __open_2(const char *pathname, int flags) {
    setup();
    char buf[PATH_MAX];
    const char *p = MAP(pathname, buf);
    if (real___open_2) return real___open_2(p, flags);
    if (real_open) return real_open(p, flags, 0);
    errno = ENOSYS;
    return -1;
}

HOOK_EXPORT int openat(int dirfd, const char *pathname, int flags, ...) {
    NEED(openat, -1);
    READ_MODE(flags, mode);
    char buf[PATH_MAX];
    return real_openat(dirfd, MAP_AT(dirfd, pathname, buf), flags, mode);
}

HOOK_EXPORT int openat64(int dirfd, const char *pathname, int flags, ...) {
    setup();
    READ_MODE(flags, mode);
    char buf[PATH_MAX];
    const char *p = MAP_AT(dirfd, pathname, buf);
    if (real_openat64) return real_openat64(dirfd, p, flags, mode);
    if (real_openat) return real_openat(dirfd, p, flags, mode);
    errno = ENOSYS;
    return -1;
}

HOOK_EXPORT int __openat_2(int dirfd, const char *pathname, int flags) {
    setup();
    char buf[PATH_MAX];
    const char *p = MAP_AT(dirfd, pathname, buf);
    if (real___openat_2) return real___openat_2(dirfd, p, flags);
    if (real_openat) return real_openat(dirfd, p, flags, 0);
    errno = ENOSYS;
    return -1;
}

/* glibc's FORTIFY names for the 64-bit variants (absent on bionic). */
HOOK_EXPORT int __open64_2(const char *pathname, int flags) {
    setup();
    char buf[PATH_MAX];
    const char *p = MAP(pathname, buf);
    if (real___open64_2) return real___open64_2(p, flags);
    if (real_open) return real_open(p, flags, 0);
    errno = ENOSYS;
    return -1;
}

HOOK_EXPORT int __openat64_2(int dirfd, const char *pathname, int flags) {
    setup();
    char buf[PATH_MAX];
    const char *p = MAP_AT(dirfd, pathname, buf);
    if (real___openat64_2) return real___openat64_2(dirfd, p, flags);
    if (real_openat) return real_openat(dirfd, p, flags, 0);
    errno = ENOSYS;
    return -1;
}

HOOK_EXPORT int creat(const char *pathname, mode_t mode) {
    NEED(creat, -1);
    char buf[PATH_MAX];
    return real_creat(MAP(pathname, buf), mode);
}

HOOK_EXPORT FILE *fopen(const char *pathname, const char *mode) {
    NEED(fopen, NULL);
    char buf[PATH_MAX];
    return real_fopen(MAP(pathname, buf), mode);
}

HOOK_EXPORT FILE *fopen64(const char *pathname, const char *mode) {
    setup();
    char buf[PATH_MAX];
    const char *p = MAP(pathname, buf);
    if (real_fopen64) return real_fopen64(p, mode);
    if (real_fopen) return real_fopen(p, mode);
    errno = ENOSYS;
    return NULL;
}

HOOK_EXPORT FILE *freopen(const char *pathname, const char *mode, FILE *stream) {
    NEED(freopen, NULL);
    char buf[PATH_MAX];
    return real_freopen(MAP(pathname, buf), mode, stream);
}

HOOK_EXPORT int stat(const char *pathname, struct stat *statbuf) {
    NEED(stat, -1);
    char buf[PATH_MAX];
    return real_stat(MAP(pathname, buf), statbuf);
}

HOOK_EXPORT int stat64(const char *pathname, struct stat64 *statbuf) {
    setup();
    char buf[PATH_MAX];
    const char *p = MAP(pathname, buf);
    if (real_stat64) return real_stat64(p, statbuf);
    if (real_stat) return real_stat(p, (struct stat *)statbuf);
    errno = ENOSYS;
    return -1;
}

HOOK_EXPORT int lstat(const char *pathname, struct stat *statbuf) {
    NEED(lstat, -1);
    char buf[PATH_MAX];
    return real_lstat(MAP(pathname, buf), statbuf);
}

HOOK_EXPORT int lstat64(const char *pathname, struct stat64 *statbuf) {
    setup();
    char buf[PATH_MAX];
    const char *p = MAP(pathname, buf);
    if (real_lstat64) return real_lstat64(p, statbuf);
    if (real_lstat) return real_lstat(p, (struct stat *)statbuf);
    errno = ENOSYS;
    return -1;
}

HOOK_EXPORT int fstatat(int dirfd, const char *pathname, struct stat *statbuf, int flags) {
    NEED(fstatat, -1);
    char buf[PATH_MAX];
    return real_fstatat(dirfd, MAP_AT(dirfd, pathname, buf), statbuf, flags);
}

HOOK_EXPORT int fstatat64(int dirfd, const char *pathname, struct stat64 *statbuf, int flags) {
    setup();
    char buf[PATH_MAX];
    const char *p = MAP_AT(dirfd, pathname, buf);
    if (real_fstatat64) return real_fstatat64(dirfd, p, statbuf, flags);
    if (real_fstatat) return real_fstatat(dirfd, p, (struct stat *)statbuf, flags);
    errno = ENOSYS;
    return -1;
}

/* Exported as "statx" through an asm label so it cannot clash with a libc prototype. Newer
 * coreutils and glibc's own stat() go through statx; bionic has it from API 30. */
HOOK_EXPORT int fakelinux_statx(int dirfd, const char *pathname, int flags, unsigned int mask,
                                void *statxbuf) __asm__("statx");
HOOK_EXPORT int fakelinux_statx(int dirfd, const char *pathname, int flags, unsigned int mask,
                                void *statxbuf) {
    NEED(statx, -1);
    char buf[PATH_MAX];
    return real_statx(dirfd, MAP_AT(dirfd, pathname, buf), flags, mask, statxbuf);
}

HOOK_EXPORT int statfs(const char *pathname, struct statfs *out) {
    NEED(statfs, -1);
    char buf[PATH_MAX];
    return real_statfs(MAP(pathname, buf), out);
}

HOOK_EXPORT int statvfs(const char *pathname, struct statvfs *out) {
    NEED(statvfs, -1);
    char buf[PATH_MAX];
    return real_statvfs(MAP(pathname, buf), out);
}

HOOK_EXPORT int access(const char *pathname, int mode) {
    NEED(access, -1);
    char buf[PATH_MAX];
    return real_access(MAP(pathname, buf), mode);
}

HOOK_EXPORT int faccessat(int dirfd, const char *pathname, int mode, int flags) {
    NEED(faccessat, -1);
    char buf[PATH_MAX];
    return real_faccessat(dirfd, MAP_AT(dirfd, pathname, buf), mode, flags);
}

/* ── Directories ────────────────────────────────────────────────────────── */

HOOK_EXPORT int mkdir(const char *pathname, mode_t mode) {
    NEED(mkdir, -1);
    char buf[PATH_MAX];
    return real_mkdir(MAP(pathname, buf), mode);
}

HOOK_EXPORT int mkdirat(int dirfd, const char *pathname, mode_t mode) {
    NEED(mkdirat, -1);
    char buf[PATH_MAX];
    return real_mkdirat(dirfd, MAP_AT(dirfd, pathname, buf), mode);
}

HOOK_EXPORT int chdir(const char *pathname) {
    NEED(chdir, -1);
    char buf[PATH_MAX];
    return real_chdir(MAP(pathname, buf));
}

HOOK_EXPORT DIR *opendir(const char *name) {
    NEED(opendir, NULL);
    char buf[PATH_MAX];
    return real_opendir(MAP(name, buf));
}

HOOK_EXPORT int scandir(const char *dirp, struct dirent ***namelist,
                        int (*filter)(const struct dirent *),
                        int (*compar)(const struct dirent **, const struct dirent **)) {
    NEED(scandir, -1);
    char buf[PATH_MAX];
    return real_scandir(MAP(dirp, buf), namelist, filter, compar);
}

HOOK_EXPORT int nftw(const char *dirpath,
                     int (*fn)(const char *, const struct stat *, int, struct FTW *),
                     int nopenfd, int flags) {
    NEED(nftw, -1);
    char buf[PATH_MAX];
    return real_nftw(MAP(dirpath, buf), fn, nopenfd, flags);
}

HOOK_EXPORT int ftw(const char *dirpath, int (*fn)(const char *, const struct stat *, int),
                    int nopenfd) {
    NEED(ftw, -1);
    char buf[PATH_MAX];
    return real_ftw(MAP(dirpath, buf), fn, nopenfd);
}

HOOK_EXPORT char *realpath(const char *path, char *resolved) {
    NEED(realpath, NULL);
    char buf[PATH_MAX];
    return real_realpath(MAP(path, buf), resolved);
}

/* FORTIFY_SOURCE form of realpath() (glibc). */
HOOK_EXPORT char *__realpath_chk(const char *path, char *resolved, size_t resolved_len) {
    NEED(__realpath_chk, NULL);
    char buf[PATH_MAX];
    return real___realpath_chk(MAP(path, buf), resolved, resolved_len);
}

HOOK_EXPORT int rmdir(const char *pathname) {
    NEED(rmdir, -1);
    char buf[PATH_MAX];
    return real_rmdir(MAP(pathname, buf));
}

/* ── Metadata ───────────────────────────────────────────────────────────── */

HOOK_EXPORT int chmod(const char *pathname, mode_t mode) {
    NEED(chmod, -1);
    char buf[PATH_MAX];
    return real_chmod(MAP(pathname, buf), mode);
}

HOOK_EXPORT int fchmodat(int dirfd, const char *pathname, mode_t mode, int flags) {
    NEED(fchmodat, -1);
    char buf[PATH_MAX];
    return real_fchmodat(dirfd, MAP_AT(dirfd, pathname, buf), mode, flags);
}

HOOK_EXPORT int chown(const char *pathname, uid_t owner, gid_t group) {
    NEED(chown, -1);
    char buf[PATH_MAX];
    return real_chown(MAP(pathname, buf), owner, group);
}

HOOK_EXPORT int lchown(const char *pathname, uid_t owner, gid_t group) {
    NEED(lchown, -1);
    char buf[PATH_MAX];
    return real_lchown(MAP(pathname, buf), owner, group);
}

HOOK_EXPORT int fchownat(int dirfd, const char *pathname, uid_t owner, gid_t group, int flags) {
    NEED(fchownat, -1);
    char buf[PATH_MAX];
    return real_fchownat(dirfd, MAP_AT(dirfd, pathname, buf), owner, group, flags);
}

HOOK_EXPORT int truncate(const char *pathname, off_t length) {
    NEED(truncate, -1);
    char buf[PATH_MAX];
    return real_truncate(MAP(pathname, buf), length);
}

HOOK_EXPORT int utime(const char *pathname, const struct utimbuf *times) {
    NEED(utime, -1);
    char buf[PATH_MAX];
    return real_utime(MAP(pathname, buf), times);
}

HOOK_EXPORT int utimensat(int dirfd, const char *pathname, const struct timespec times[2],
                          int flags) {
    NEED(utimensat, -1);
    char buf[PATH_MAX];
    /* utimensat(fd, NULL, ...) is futimens(); NULL passes through unchanged. */
    return real_utimensat(dirfd, MAP_AT(dirfd, pathname, buf), times, flags);
}

HOOK_EXPORT int utimes(const char *pathname, const struct timeval times[2]) {
    NEED(utimes, -1);
    char buf[PATH_MAX];
    return real_utimes(MAP(pathname, buf), times);
}

HOOK_EXPORT int lutimes(const char *pathname, const struct timeval times[2]) {
    NEED(lutimes, -1);
    char buf[PATH_MAX];
    return real_lutimes(MAP(pathname, buf), times);
}

HOOK_EXPORT ssize_t getxattr(const char *path, const char *name, void *value, size_t size) {
    NEED(getxattr, -1);
    char buf[PATH_MAX];
    return real_getxattr(MAP(path, buf), name, value, size);
}

HOOK_EXPORT ssize_t lgetxattr(const char *path, const char *name, void *value, size_t size) {
    NEED(lgetxattr, -1);
    char buf[PATH_MAX];
    return real_lgetxattr(MAP(path, buf), name, value, size);
}

HOOK_EXPORT int setxattr(const char *path, const char *name, const void *value, size_t size,
                         int flags) {
    NEED(setxattr, -1);
    char buf[PATH_MAX];
    return real_setxattr(MAP(path, buf), name, value, size, flags);
}

HOOK_EXPORT int lsetxattr(const char *path, const char *name, const void *value, size_t size,
                          int flags) {
    NEED(lsetxattr, -1);
    char buf[PATH_MAX];
    return real_lsetxattr(MAP(path, buf), name, value, size, flags);
}

HOOK_EXPORT ssize_t listxattr(const char *path, char *list, size_t size) {
    NEED(listxattr, -1);
    char buf[PATH_MAX];
    return real_listxattr(MAP(path, buf), list, size);
}

HOOK_EXPORT ssize_t llistxattr(const char *path, char *list, size_t size) {
    NEED(llistxattr, -1);
    char buf[PATH_MAX];
    return real_llistxattr(MAP(path, buf), list, size);
}

HOOK_EXPORT int removexattr(const char *path, const char *name) {
    NEED(removexattr, -1);
    char buf[PATH_MAX];
    return real_removexattr(MAP(path, buf), name);
}

HOOK_EXPORT int lremovexattr(const char *path, const char *name) {
    NEED(lremovexattr, -1);
    char buf[PATH_MAX];
    return real_lremovexattr(MAP(path, buf), name);
}

/* ── Names: unlink, rename, links, special files ────────────────────────── */

HOOK_EXPORT int unlink(const char *pathname) {
    NEED(unlink, -1);
    char buf[PATH_MAX];
    return real_unlink(MAP(pathname, buf));
}

HOOK_EXPORT int unlinkat(int dirfd, const char *pathname, int flags) {
    NEED(unlinkat, -1);
    char buf[PATH_MAX];
    return real_unlinkat(dirfd, MAP_AT(dirfd, pathname, buf), flags);
}

HOOK_EXPORT int rename(const char *oldpath, const char *newpath) {
    NEED(rename, -1);
    char oldbuf[PATH_MAX], newbuf[PATH_MAX];
    return real_rename(MAP(oldpath, oldbuf), MAP(newpath, newbuf));
}

HOOK_EXPORT int renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath) {
    NEED(renameat, -1);
    char oldbuf[PATH_MAX], newbuf[PATH_MAX];
    return real_renameat(olddirfd, MAP_AT(olddirfd, oldpath, oldbuf), newdirfd,
                         MAP_AT(newdirfd, newpath, newbuf));
}

HOOK_EXPORT ssize_t readlink(const char *pathname, char *out, size_t bufsiz) {
    NEED(readlink, -1);
    char buf[PATH_MAX];
    return real_readlink(MAP(pathname, buf), out, bufsiz);
}

HOOK_EXPORT ssize_t readlinkat(int dirfd, const char *pathname, char *out, size_t bufsiz) {
    NEED(readlinkat, -1);
    char buf[PATH_MAX];
    return real_readlinkat(dirfd, MAP_AT(dirfd, pathname, buf), out, bufsiz);
}

/* FORTIFY_SOURCE forms of readlink()/readlinkat() (bionic and glibc). */
HOOK_EXPORT ssize_t __readlink_chk(const char *pathname, char *out, size_t bufsiz,
                                   size_t out_size) {
    NEED(__readlink_chk, -1);
    char buf[PATH_MAX];
    return real___readlink_chk(MAP(pathname, buf), out, bufsiz, out_size);
}

HOOK_EXPORT ssize_t __readlinkat_chk(int dirfd, const char *pathname, char *out, size_t bufsiz,
                                     size_t out_size) {
    NEED(__readlinkat_chk, -1);
    char buf[PATH_MAX];
    return real___readlinkat_chk(dirfd, MAP_AT(dirfd, pathname, buf), out, bufsiz, out_size);
}

/* Link targets are stored verbatim, so only Termux's own paths are rewritten there. */
HOOK_EXPORT int symlink(const char *target, const char *linkpath) {
    NEED(symlink, -1);
    char targetbuf[PATH_MAX], linkbuf[PATH_MAX];
    return real_symlink(map_path_ex(target, 0, MAP_TERMUX_ONLY, targetbuf, sizeof(targetbuf)),
                        MAP(linkpath, linkbuf));
}

HOOK_EXPORT int symlinkat(const char *target, int dirfd, const char *linkpath) {
    NEED(symlinkat, -1);
    char targetbuf[PATH_MAX], linkbuf[PATH_MAX];
    return real_symlinkat(map_path_ex(target, 0, MAP_TERMUX_ONLY, targetbuf, sizeof(targetbuf)),
                          dirfd, MAP_AT(dirfd, linkpath, linkbuf));
}

HOOK_EXPORT int link(const char *oldpath, const char *newpath) {
    NEED(link, -1);
    char oldbuf[PATH_MAX], newbuf[PATH_MAX];
    return real_link(MAP(oldpath, oldbuf), MAP(newpath, newbuf));
}

HOOK_EXPORT int linkat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath,
                       int flags) {
    NEED(linkat, -1);
    char oldbuf[PATH_MAX], newbuf[PATH_MAX];
    return real_linkat(olddirfd, MAP_AT(olddirfd, oldpath, oldbuf), newdirfd,
                       MAP_AT(newdirfd, newpath, newbuf), flags);
}

HOOK_EXPORT int mknod(const char *pathname, mode_t mode, dev_t dev) {
    NEED(mknod, -1);
    char buf[PATH_MAX];
    return real_mknod(MAP(pathname, buf), mode, dev);
}

HOOK_EXPORT int mknodat(int dirfd, const char *pathname, mode_t mode, dev_t dev) {
    NEED(mknodat, -1);
    char buf[PATH_MAX];
    return real_mknodat(dirfd, MAP_AT(dirfd, pathname, buf), mode, dev);
}

HOOK_EXPORT int mkfifo(const char *pathname, mode_t mode) {
    NEED(mkfifo, -1);
    char buf[PATH_MAX];
    return real_mkfifo(MAP(pathname, buf), mode);
}

HOOK_EXPORT int mkfifoat(int dirfd, const char *pathname, mode_t mode) {
    NEED(mkfifoat, -1);
    char buf[PATH_MAX];
    return real_mkfifoat(dirfd, MAP_AT(dirfd, pathname, buf), mode);
}

/* ── Temporary files: the caller's template must receive the generated name ── */

static void copy_back_suffix(char *template, const char *filled) {
    size_t tlen = strlen(template), flen = strlen(filled);
    const size_t n = 6; /* "XXXXXX" */
    if (tlen < n || flen < n) return;
    memcpy(template + tlen - n, filled + flen - n, n);
}

HOOK_EXPORT int mkstemp(char *template) {
    NEED(mkstemp, -1);
    char buf[PATH_MAX];
    if (MAP(template, buf) == template) return real_mkstemp(template);
    int fd = real_mkstemp(buf);
    if (fd >= 0) copy_back_suffix(template, buf);
    return fd;
}

HOOK_EXPORT int mkostemp(char *template, int flags) {
    NEED(mkostemp, -1);
    char buf[PATH_MAX];
    if (MAP(template, buf) == template) return real_mkostemp(template, flags);
    int fd = real_mkostemp(buf, flags);
    if (fd >= 0) copy_back_suffix(template, buf);
    return fd;
}

HOOK_EXPORT char *mkdtemp(char *template) {
    NEED(mkdtemp, NULL);
    char buf[PATH_MAX];
    if (MAP(template, buf) == template) return real_mkdtemp(template);
    if (!real_mkdtemp(buf)) return NULL;
    copy_back_suffix(template, buf);
    return template;
}

/* ── exec and spawn ─────────────────────────────────────────────────────── */

struct exec_plan {
    const char *path;       /* program to hand to the real execve/posix_spawn */
    const char *interp;     /* set when the "#!" interpreter was redirected */
    const char *interp_arg; /* optional single interpreter argument */
    char path_buf[PATH_MAX];
    char interp_buf[PATH_MAX];
    char line[256];
};

/*
 * Maps the program path and, for scripts, the interpreter. Only a redirected
 * interpreter is handled here; every other script is left to the kernel.
 * Uses no malloc, so it is safe between vfork() and exec.
 */
static void plan_exec(const char *path, struct exec_plan *plan) {
    plan->interp = NULL;
    plan->interp_arg = NULL;
    plan->path = map_path_ex(path, 1, MAP_ALL, plan->path_buf, sizeof(plan->path_buf));
    if (!plan->path || !real_open) return;

    int fd = real_open(plan->path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return;
    ssize_t n;
    do {
        n = read(fd, plan->line, sizeof(plan->line) - 1);
    } while (n < 0 && errno == EINTR);
    close(fd);
    if (n < 3 || plan->line[0] != '#' || plan->line[1] != '!') return;
    plan->line[n] = '\0';

    char *nl = strchr(plan->line, '\n');
    if (nl) *nl = '\0';
    char *p = plan->line + 2;
    while (*p == ' ' || *p == '\t') p++;
    if (!*p) return;
    char *interp = p;
    while (*p && *p != ' ' && *p != '\t') p++;
    if (*p) {
        *p++ = '\0';
        while (*p == ' ' || *p == '\t') p++;
        /* Linux passes the rest of the line as one argument, trailing blanks trimmed. */
        char *end = p + strlen(p);
        while (end > p && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) *--end = '\0';
        if (*p) plan->interp_arg = p;
    }
    size_t ilen = strlen(interp);
    while (ilen > 0 && interp[ilen - 1] == '\r') interp[--ilen] = '\0';

    const char *mapped =
        map_path_ex(interp, 0, MAP_ALL, plan->interp_buf, sizeof(plan->interp_buf));
    if (mapped != interp) plan->interp = mapped;
}

static size_t count_args(char *const argv[]) {
    size_t n = 0;
    if (argv) while (argv[n]) n++;
    return n;
}

/* Builds {interp, [arg], script, argv[1..], NULL}; `out` needs argc + 3 slots. */
static void build_script_argv(const struct exec_plan *plan, char *const argv[], char **out) {
    size_t i = 0;
    out[i++] = (char *)plan->interp;
    if (plan->interp_arg) out[i++] = (char *)plan->interp_arg;
    out[i++] = (char *)plan->path;
    if (argv && argv[0]) {
        for (size_t k = 1; argv[k]; k++) out[i++] = argv[k];
    }
    out[i] = NULL;
}

/* Runs `interp [arg] script args...` without malloc. */
static int exec_vector(const char *program, const struct exec_plan *plan, char *const argv[],
                       char *const envp[]) {
    size_t slots = count_args(argv) + 3;
    char *small[64];
    char **args = small;
    size_t bytes = slots * sizeof(char *);
    if (slots > sizeof(small) / sizeof(small[0])) {
        args = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (args == MAP_FAILED) {
            errno = E2BIG;
            return -1;
        }
    }
    build_script_argv(plan, argv, args);
    int rc = real_execve(program, args, envp);
    int saved = errno;
    if (args != small) munmap(args, bytes);
    errno = saved;
    return rc;
}

static int exec_with_plan(const char *path, char *const argv[], char *const envp[]) {
    if (!real_execve) {
        errno = ENOSYS;
        return -1;
    }
    struct exec_plan plan;
    plan_exec(path, &plan);
    if (!plan.interp) return real_execve(plan.path, argv, envp);
    return exec_vector(plan.interp, &plan, argv, envp);
}

HOOK_EXPORT int execve(const char *path, char *const argv[], char *const envp[]) {
    setup();
    return exec_with_plan(path, argv, envp);
}

HOOK_EXPORT int execv(const char *path, char *const argv[]) {
    setup();
    return exec_with_plan(path, argv, environ);
}

/* POSIX: the search PATH comes from the caller's environment, not from envp. */
static const char *search_path(char *fallback, size_t size) {
    const char *path = getenv("PATH");
    if (path && *path) return path;
    format_path(fallback, size, g_prefix, "/bin:/system/bin");
    return fallback;
}

/* Calls fn(candidate) for each PATH entry joined with `file`; stops when fn returns nonzero. */
static int for_each_in_path(const char *file, int (*fn)(const char *, void *), void *ctx) {
    char fallback[PATH_MAX];
    const char *dir = search_path(fallback, sizeof(fallback));
    size_t flen = strlen(file);
    for (;;) {
        const char *end = strchr(dir, ':');
        size_t dlen = end ? (size_t)(end - dir) : strlen(dir);
        char candidate[PATH_MAX];
        if (dlen + 1 + flen + 1 <= sizeof(candidate)) {
            if (dlen == 0) {
                memcpy(candidate, file, flen + 1); /* empty entry means the cwd */
            } else {
                memcpy(candidate, dir, dlen);
                candidate[dlen] = '/';
                memcpy(candidate + dlen + 1, file, flen + 1);
            }
            if (fn(candidate, ctx)) return 1;
        }
        if (!end) return 0;
        dir = end + 1;
    }
}

struct execvp_ctx {
    char *const *argv;
    char *const *envp;
    int saw_eacces;
    int fatal;
};

static int try_exec_candidate(const char *candidate, void *opaque) {
    struct execvp_ctx *ctx = opaque;
    exec_with_plan(candidate, ctx->argv, ctx->envp);
    switch (errno) {
        case EACCES:
            ctx->saw_eacces = 1;
            return 0;
        case ENOENT:
        case ENOTDIR:
        case ELOOP:
        case ENAMETOOLONG:
        case ESTALE:
        case ENODEV:
        case ETIMEDOUT:
            return 0;
        case ENOEXEC: {
            /* No "#!" and not a binary: POSIX says run it with sh. */
            struct exec_plan plan;
            if (!format_path(plan.interp_buf, sizeof(plan.interp_buf), g_prefix, "/bin/sh")) {
                ctx->fatal = ENAMETOOLONG;
                return 1;
            }
            plan.interp = plan.interp_buf;
            plan.interp_arg = NULL;
            plan.path = map_path_ex(candidate, 1, MAP_ALL, plan.path_buf, sizeof(plan.path_buf));
            exec_vector(plan.interp, &plan, ctx->argv, ctx->envp);
            ctx->fatal = errno;
            return 1;
        }
        default:
            ctx->fatal = errno;
            return 1;
    }
}

HOOK_EXPORT int execvpe(const char *file, char *const argv[], char *const envp[]) {
    setup();
    if (!*file) {
        errno = ENOENT;
        return -1;
    }
    if (strchr(file, '/')) return exec_with_plan(file, argv, envp);

    struct execvp_ctx ctx = {argv, envp, 0, 0};
    if (for_each_in_path(file, try_exec_candidate, &ctx)) {
        errno = ctx.fatal;
        return -1;
    }
    errno = ctx.saw_eacces ? EACCES : ENOENT;
    return -1;
}

HOOK_EXPORT int execvp(const char *file, char *const argv[]) {
    return execvpe(file, argv, environ);
}

/* execl*: copy the variadic list into a stack vector, then use the vector forms. */
#define COLLECT_ARGS(arg, argv_name, after)                                  \
    size_t argc_ = 1;                                                        \
    {                                                                        \
        va_list count_;                                                      \
        va_start(count_, arg);                                               \
        while (va_arg(count_, char *)) argc_++;                              \
        va_end(count_);                                                      \
    }                                                                        \
    char *argv_name[argc_ + 1];                                              \
    {                                                                        \
        va_list list_;                                                       \
        va_start(list_, arg);                                                \
        argv_name[0] = (char *)(arg);                                        \
        for (size_t i_ = 1; i_ <= argc_; i_++) argv_name[i_] = va_arg(list_, char *); \
        after;                                                               \
        va_end(list_);                                                       \
    }

HOOK_EXPORT int execl(const char *path, const char *arg, ...) {
    COLLECT_ARGS(arg, argv, (void)0);
    return execv(path, argv);
}

HOOK_EXPORT int execlp(const char *file, const char *arg, ...) {
    COLLECT_ARGS(arg, argv, (void)0);
    return execvp(file, argv);
}

HOOK_EXPORT int execle(const char *path, const char *arg, ...) {
    char *const *envp = NULL;
    /* The terminating NULL is argv[argc_]; envp follows it. */
    COLLECT_ARGS(arg, argv, envp = va_arg(list_, char *const *));
    return execve(path, argv, envp);
}

HOOK_EXPORT int posix_spawn(pid_t *pid, const char *path,
                            const posix_spawn_file_actions_t *file_actions,
                            const posix_spawnattr_t *attrp, char *const argv[],
                            char *const envp[]) {
    setup();
    if (!real_posix_spawn) return ENOSYS;
    struct exec_plan plan;
    plan_exec(path, &plan);
    if (!plan.interp) return real_posix_spawn(pid, plan.path, file_actions, attrp, argv, envp);

    char **args = malloc((count_args(argv) + 3) * sizeof(char *));
    if (!args) return ENOMEM;
    build_script_argv(&plan, argv, args);
    int rc = real_posix_spawn(pid, plan.interp, file_actions, attrp, args, envp);
    free(args);
    return rc;
}

struct spawnp_ctx {
    const char *found;
    char found_buf[PATH_MAX];
    int result;
};

static int find_executable(const char *candidate, void *opaque) {
    struct spawnp_ctx *ctx = opaque;
    char buf[PATH_MAX];
    const char *mapped = map_path_ex(candidate, 1, MAP_ALL, buf, sizeof(buf));
    struct stat st;
    if (!real_stat || real_stat(mapped, &st) != 0 || !S_ISREG(st.st_mode)) return 0;
    if (!real_access || real_access(mapped, X_OK) != 0) {
        ctx->result = EACCES;
        return 0;
    }
    snprintf(ctx->found_buf, sizeof(ctx->found_buf), "%s", candidate);
    ctx->found = ctx->found_buf;
    return 1;
}

HOOK_EXPORT int posix_spawnp(pid_t *pid, const char *file,
                             const posix_spawn_file_actions_t *file_actions,
                             const posix_spawnattr_t *attrp, char *const argv[],
                             char *const envp[]) {
    setup();
    if (!*file) return ENOENT;
    if (strchr(file, '/')) return posix_spawn(pid, file, file_actions, attrp, argv, envp);

    struct spawnp_ctx ctx;
    ctx.found = NULL;
    ctx.result = ENOENT;
    if (!for_each_in_path(file, find_executable, &ctx)) return ctx.result;
    return posix_spawn(pid, ctx.found, file_actions, attrp, argv, envp);
}

/* ── dlopen ─────────────────────────────────────────────────────────────── */

HOOK_EXPORT void *dlopen(const char *filename, int flag) {
    NEED(dlopen, NULL);
    char buf[PATH_MAX];
    const char *mapped = MAP(filename, buf);
    void *ret = real_dlopen(mapped, flag);
    if (!ret && mapped != filename) {
        HOOK_LOG("dlopen failed for %s -> %s: %s", filename, mapped, dlerror());
    }
    return ret;
}
