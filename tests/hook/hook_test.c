/*
 * Host tests for app/assets/socket_hook.c.
 *
 * run.sh builds the hook for the host libc, lays out a fake app sandbox and
 * runs this program with the hook preloaded. Each check prints PASS or FAIL;
 * the exit status is the number of failures.
 *
 * Environment (set by run.sh):
 *   HOOKTEST_PREFIX   <app>/files/usr (canonical)
 *   HOOKTEST_APPDATA  <app>
 *   TMPDIR            <app>/files/tmp
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define TERMUX "/data/data/com.termux"
#define TUSR TERMUX "/files/usr"

static int failures;
static const char *P, *A, *T;

static void check(int ok, const char *name, const char *fmt, ...) {
    printf("%s  %s", ok ? "PASS" : "FAIL", name);
    if (!ok && fmt) {
        printf(": ");
        va_list ap;
        va_start(ap, fmt);
        vprintf(fmt, ap);
        va_end(ap);
    }
    printf("\n");
    if (!ok) failures++;
}

static char *cat3(const char *a, const char *b, const char *c) {
    static char bufs[64][PATH_MAX];
    static int next;
    char *out = bufs[next++ % 64];
    snprintf(out, PATH_MAX, "%s%s%s", a, b, c);
    return out;
}

/* ── Mapping table ─────────────────────────────────────────────────────── */

typedef const char *(*map_fn)(const char *, char *, size_t);

static void test_mapping_table(void) {
    map_fn map = (map_fn)dlsym(RTLD_DEFAULT, "fakelinux_map_path");
    check(map != NULL, "hook is preloaded", "fakelinux_map_path not found");
    if (!map) return;

    struct { const char *in; const char *want; } cases[] = {
        {TUSR "/bin/bash", cat3(P, "/bin/bash", "")},
        {TUSR, P},
        {TUSR "/", cat3(P, "/", "")},
        {TUSR "/tmp/x", cat3(T, "/x", "")},
        {TUSR "/tmp", T},
        {TERMUX "/files/home/.bashrc", cat3(A, "/files/home/.bashrc", "")},
        {TERMUX "/cache/x", cat3(A, "/cache/x", "")},
        {TERMUX, A},
        {TERMUX "/files/usrlocal", cat3(A, "/files/usrlocal", "")},
        {"/data/data/com.termuxfoo/x", "/data/data/com.termuxfoo/x"},
        {"/bin/sh", cat3(P, "/bin/sh", "")},
        {"/usr/bin/env", cat3(P, "/bin/env", "")},
        {"/usr", P},
        {"/lib/libc.so", cat3(P, "/lib/libc.so", "")},
        {"/etc/hosts", cat3(P, "/etc/hosts", "")},
        {"/var/run/x", cat3(P, "/var/run/x", "")},
        {"/tmp/.X11-unix/X0", cat3(T, "/.X11-unix/X0", "")},
        {"/tmpfoo", "/tmpfoo"},
        {"/binx", "/binx"},
        {"/system/bin/sh", "/system/bin/sh"},
        {"/sdcard/Download", "/sdcard/Download"},
        {"data/data/com.termux/files/usr/bin/x", cat3(P, "/bin/x", "")},
        {"./data/data/com.termux/files/usr/bin/x", cat3(P, "/bin/x", "")},
        {"relative/path", "relative/path"},
        {cat3(P, "/bin/bash", ""), cat3(P, "/bin/bash", "")},
        {"", ""},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char out[PATH_MAX];
        const char *got = map(cases[i].in, out, sizeof(out));
        char name[PATH_MAX + 16];
        snprintf(name, sizeof(name), "map %s", cases[i].in[0] ? cases[i].in : "(empty)");
        check(strcmp(got, cases[i].want) == 0, name, "got %s, want %s", got, cases[i].want);
    }

    /* A redirect that would not fit PATH_MAX leaves the path alone instead of truncating it. */
    char longpath[PATH_MAX];
    memset(longpath, 'a', sizeof(longpath));
    memcpy(longpath, "/bin/", 5); /* the redirect makes this longer */
    longpath[PATH_MAX - 10] = '\0';
    char out[PATH_MAX];
    check(map(longpath, out, sizeof(out)) == longpath, "overlong path is left unchanged", NULL);
}

/* ── File calls ────────────────────────────────────────────────────────── */

static int read_file(int fd, char *buf, size_t size) {
    ssize_t n = read(fd, buf, size - 1);
    if (n < 0) return -1;
    buf[n] = '\0';
    char *nl = strchr(buf, '\n');
    if (nl) *nl = '\0';
    return 0;
}

static void test_files(void) {
    char buf[256];

    int fd = open(TUSR "/etc/marker.conf", O_RDONLY);
    check(fd >= 0 && read_file(fd, buf, sizeof(buf)) == 0 && strcmp(buf, "termux-usr") == 0,
          "open() a Termux prefix file", "fd=%d errno=%d", fd, errno);
    if (fd >= 0) close(fd);

    FILE *f = fopen(TUSR "/etc/marker.conf", "r");
    check(f && fgets(buf, sizeof(buf), f), "fopen() a Termux prefix file", "errno=%d", errno);
    if (f) fclose(f);

    struct stat st;
    check(stat(TERMUX "/files/home/.marker", &st) == 0, "stat() under Termux home",
          "errno=%d (home must not collapse onto the prefix)", errno);

    check(access("/bin/sh-marker", X_OK) == 0, "access() /bin maps to <prefix>/bin",
          "errno=%d", errno);
    check(access("/usr/bin/sh-marker", X_OK) == 0, "access() /usr/bin maps to <prefix>/bin",
          "errno=%d", errno);

    int root = open(A, O_RDONLY | O_DIRECTORY);
    fd = openat(root, TUSR "/etc/marker.conf", O_RDONLY);
    check(fd >= 0, "openat() with a real dirfd still maps absolute paths", "errno=%d", errno);
    if (fd >= 0) close(fd);
    check(fstatat(root, TUSR "/etc/marker.conf", &st, 0) == 0,
          "fstatat() with a real dirfd maps absolute paths", "errno=%d", errno);
    close(root);
#ifdef STATX_BASIC_STATS
    struct statx stx;
    check(statx(AT_FDCWD, TUSR "/etc/marker.conf", 0, STATX_BASIC_STATS, &stx) == 0,
          "statx() maps Termux paths", "errno=%d", errno);
#endif
    DIR *listing = opendir(TUSR "/bin");
    check(listing != NULL, "opendir() on a Termux bin directory", "errno=%d", errno);
    if (listing) closedir(listing);

    check(chdir("/") == 0, "chdir() to /", NULL);
    fd = open("data/data/com.termux/files/usr/etc/marker.conf", O_RDONLY);
    check(fd >= 0, "relative data/data/com.termux path (dpkg style)", "errno=%d", errno);
    if (fd >= 0) close(fd);

    fd = open(TUSR "/etc/created.conf", O_CREAT | O_WRONLY | O_TRUNC, 0640);
    check(fd >= 0 && fstat(fd, &st) == 0 && (st.st_mode & 0777) == 0640,
          "open(O_CREAT) passes the mode through", "errno=%d mode=%o", errno,
          (unsigned)(st.st_mode & 0777));
    if (fd >= 0) close(fd);
    check(rename(TUSR "/etc/created.conf", TUSR "/etc/renamed.conf") == 0 &&
              access(cat3(P, "/etc/renamed.conf", ""), F_OK) == 0,
          "rename() maps both paths", "errno=%d", errno);
    check(unlink(TUSR "/etc/renamed.conf") == 0, "unlink()", "errno=%d", errno);
    check(mkdir(TUSR "/var/newdir", 0755) == 0 && rmdir(TUSR "/var/newdir") == 0,
          "mkdir() and rmdir()", "errno=%d", errno);
}

static void test_directories(void) {
    DIR *d = opendir(TUSR "/bin");
    int found = 0;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) found |= strcmp(e->d_name, "sh-marker") == 0;
        closedir(d);
    }
    check(d && found, "opendir() a Termux prefix directory", "errno=%d", errno);

    struct dirent **list = NULL;
    int n = scandir(TUSR "/bin", &list, NULL, alphasort);
    check(n > 0, "scandir() a Termux prefix directory", "errno=%d", errno);
    for (int i = 0; i < n; i++) free(list[i]);
    free(list);

    char cwd[PATH_MAX];
    check(chdir(TUSR "/etc") == 0 && getcwd(cwd, sizeof(cwd)) &&
              strcmp(cwd, cat3(P, "/etc", "")) == 0,
          "chdir() into a Termux prefix directory", "cwd=%s errno=%d", cwd, errno);
    check(chdir("/") == 0, "chdir() back to /", NULL);

    char resolved[PATH_MAX];
    char *r = realpath(TUSR "/etc/marker.conf", resolved);
    check(r && strcmp(r, cat3(P, "/etc/marker.conf", "")) == 0, "realpath() a Termux path",
          "got %s errno=%d", r ? r : "(null)", errno);
}

static void test_links_and_temp(void) {
    char target[PATH_MAX];
    unlink(cat3(P, "/bin/link-termux", ""));
    check(symlink(TUSR "/bin/sh-marker", TUSR "/bin/link-termux") == 0, "symlink() Termux target",
          "errno=%d", errno);
    ssize_t n = readlink(cat3(P, "/bin/link-termux", ""), target, sizeof(target) - 1);
    if (n >= 0) target[n] = '\0';
    check(n > 0 && strcmp(target, cat3(P, "/bin/sh-marker", "")) == 0,
          "symlink() stores the redirected Termux target", "target=%s", n > 0 ? target : "");

    unlink(cat3(P, "/bin/link-system", ""));
    check(symlink("/system/bin/sh", TUSR "/bin/link-system") == 0, "symlink() other target",
          "errno=%d", errno);
    n = readlink(cat3(P, "/bin/link-system", ""), target, sizeof(target) - 1);
    if (n >= 0) target[n] = '\0';
    check(n > 0 && strcmp(target, "/system/bin/sh") == 0, "symlink() keeps other targets verbatim",
          "target=%s", n > 0 ? target : "");

    char tmpl[] = TUSR "/tmp/hookXXXXXX";
    int fd = mkstemp(tmpl);
    const char *name = strrchr(tmpl, '/') + 1;
    check(fd >= 0 && strcmp(name, "hookXXXXXX") != 0 &&
              access(cat3(T, "/", name), F_OK) == 0,
          "mkstemp() creates in $TMPDIR and fills the caller's template", "tmpl=%s errno=%d",
          tmpl, errno);
    if (fd >= 0) {
        close(fd);
        unlink(tmpl);
    }

    char dtmpl[] = "/tmp/hookdirXXXXXX";
    char *dir = mkdtemp(dtmpl);
    check(dir == dtmpl && access(cat3(T, "/", strrchr(dtmpl, '/') + 1), F_OK) == 0,
          "mkdtemp() under /tmp goes to $TMPDIR", "dir=%s", dtmpl);
    if (dir) rmdir(dtmpl);
}

static void test_sockets(void) {
    mkdir("/tmp/.X11-unix", 0700);
    unlink("/tmp/.X11-unix/X0");
    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strcpy(addr.sun_path, "/tmp/.X11-unix/X0");
    int bound = bind(srv, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(srv, 1) == 0;
    struct stat st;
    check(bound && stat(cat3(T, "/.X11-unix/X0", ""), &st) == 0 && S_ISSOCK(st.st_mode),
          "bind() /tmp/.X11-unix/X0 lands in $TMPDIR", "errno=%d", errno);

    int cli = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un caddr = {.sun_family = AF_UNIX};
    strcpy(caddr.sun_path, TUSR "/tmp/.X11-unix/X0");
    check(connect(cli, (struct sockaddr *)&caddr, sizeof(caddr)) == 0,
          "connect() to the Termux X11 socket path", "errno=%d", errno);
    close(cli);

    cli = socket(AF_UNIX, SOCK_STREAM, 0);
    socklen_t len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) +
                                strlen("/tmp/.X11-unix/X0") + 1);
    strcpy(caddr.sun_path, "/tmp/.X11-unix/X0");
    check(connect(cli, (struct sockaddr *)&caddr, len) == 0,
          "connect() with an exact-length address", "errno=%d", errno);
    close(cli);
    close(srv);
    unlink("/tmp/.X11-unix/X0");
}

/* ── exec family ───────────────────────────────────────────────────────── */

/* Runs `fn` in a child with stdout captured; returns the first line of output. */
static const char *run_child(void (*fn)(void *), void *arg) {
    static char out[512];
    int fds[2];
    if (pipe(fds) != 0) return "";
    pid_t pid = fork();
    if (pid == 0) {
        dup2(fds[1], 1);
        close(fds[0]);
        close(fds[1]);
        fn(arg);
        _exit(127);
    }
    close(fds[1]);
    ssize_t n = 0, r;
    while ((r = read(fds[0], out + n, sizeof(out) - 1 - (size_t)n)) > 0) n += r;
    out[n > 0 ? n : 0] = '\0';
    char *nl = strchr(out, '\n');
    if (nl) *nl = '\0';
    close(fds[0]);
    waitpid(pid, NULL, 0);
    return out;
}

static char *const hello_argv[] = {"hello", "arg", NULL};

static void do_execve(void *arg) {
    execve((const char *)arg, hello_argv, environ);
}

static void do_execv(void *arg) {
    execv((const char *)arg, hello_argv);
}

static void do_execvp(void *arg) {
    setenv("PATH", TUSR "/bin", 1);
    execvp((const char *)arg, hello_argv);
}

static void do_execl(void *arg) {
    execl((const char *)arg, "hello", "arg", (char *)NULL);
}

static void do_execlp(void *arg) {
    setenv("PATH", "/nonexistent:" TUSR "/bin", 1);
    execlp((const char *)arg, "hello", "arg", (char *)NULL);
}

static void do_execle(void *arg) {
    char *env[] = {"HOOKTEST_ENV=from-execle", NULL};
    execle((const char *)arg, "hello", "arg", (char *)NULL, env);
}

static void test_exec(void) {
    check(strcmp(run_child(do_execve, TUSR "/bin/hello"), "hello:arg") == 0,
          "execve() a script whose #! is a Termux path", "output=%s",
          run_child(do_execve, TUSR "/bin/hello"));
    check(strcmp(run_child(do_execv, TUSR "/bin/hello-env"), "hello:arg") == 0,
          "execv() a script with #!/usr/bin/env sh", "output=%s",
          run_child(do_execv, TUSR "/bin/hello-env"));
    check(strcmp(run_child(do_execv, "/bin/hello-bin-sh"), "hello:arg") == 0,
          "execv() /bin/... with #!/bin/sh -e (interpreter argument kept)", "output=%s",
          run_child(do_execv, "/bin/hello-bin-sh"));
    check(strcmp(run_child(do_execvp, "hello"), "hello:arg") == 0,
          "execvp() searches a Termux PATH", "output=%s", run_child(do_execvp, "hello"));
    check(strcmp(run_child(do_execl, TUSR "/bin/hello"), "hello:arg") == 0, "execl()",
          "output=%s", run_child(do_execl, TUSR "/bin/hello"));
    check(strcmp(run_child(do_execlp, "hello"), "hello:arg") == 0,
          "execlp() skips missing PATH entries", "output=%s", run_child(do_execlp, "hello"));
    check(strcmp(run_child(do_execle, TUSR "/bin/hello-printenv"), "from-execle") == 0,
          "execle() passes its environment", "output=%s",
          run_child(do_execle, TUSR "/bin/hello-printenv"));

    errno = 0;
    char *argv[] = {"missing", NULL};
    int rc = execvp("definitely-missing-command", argv);
    check(rc == -1 && errno == ENOENT, "execvp() of a missing command fails with ENOENT",
          "errno=%d", errno);
}

static void test_spawn(void) {
    int fds[2];
    if (pipe(fds) != 0) {
        check(0, "pipe()", "errno=%d", errno);
        return;
    }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, fds[1], 1);
    posix_spawn_file_actions_addclose(&fa, fds[0]);
    setenv("PATH", TUSR "/bin", 1);
    pid_t pid;
    int rc = posix_spawnp(&pid, "hello", &fa, NULL, hello_argv, environ);
    close(fds[1]);
    char out[128] = {0};
    if (rc == 0) {
        if (read(fds[0], out, sizeof(out) - 1) < 0) out[0] = '\0';
        waitpid(pid, NULL, 0);
    }
    char *nl = strchr(out, '\n');
    if (nl) *nl = '\0';
    check(rc == 0 && strcmp(out, "hello:arg") == 0, "posix_spawnp() a Termux script",
          "rc=%d output=%s", rc, out);
    close(fds[0]);

    rc = posix_spawnp(&pid, "definitely-missing-command", NULL, NULL, hello_argv, environ);
    check(rc == ENOENT, "posix_spawnp() of a missing command returns ENOENT", "rc=%d", rc);
    posix_spawn_file_actions_destroy(&fa);
}

int main(void) {
    P = getenv("HOOKTEST_PREFIX");
    A = getenv("HOOKTEST_APPDATA");
    T = getenv("TMPDIR");
    if (!P || !A || !T) {
        fprintf(stderr, "run this through tests/hook/run.sh\n");
        return 2;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    test_mapping_table();
    test_files();
    test_directories();
    test_links_and_temp();
    test_sockets();
    test_exec();
    test_spawn();
    printf("\n%d failure(s)\n", failures);
    return failures > 125 ? 125 : failures;
}
