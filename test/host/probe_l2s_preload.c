#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static pid_t race_child = -1;

static pid_t waitpid_retry(pid_t pid, int *status, int options)
{
    pid_t rc;
    do {
        rc = waitpid(pid, status, options);
    } while (rc < 0 && errno == EINTR);
    return rc;
}

static void cleanup_race_child(void)
{
    int status;
    if (race_child > 0 && waitpid_retry(race_child, &status, WNOHANG) == 0) {
        /* Only the private, still-unreaped fixture child. */
        (void)kill(race_child, SIGKILL);
        (void)waitpid_retry(race_child, &status, 0);
    }
}

static int check_payload(const char *path, const char *expected)
{
    char buf[128] = {0};
    FILE *f = fopen(path, "r");
    if (f == NULL) return -1;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    int saved = ferror(f) ? EIO : 0;
    fclose(f);
    if (saved || strcmp(buf, expected) != 0) { errno = saved ? saved : EIO; return -1; }
    (void)n;
    return 0;
}

static int io_full(int fd, void *buffer, size_t length, int writing)
{
    size_t done = 0;
    while (done < length) {
        ssize_t n = writing ? write(fd, (char *)buffer + done, length - done)
                            : read(fd, (char *)buffer + done, length - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

static int physical_lstat(const char *path, struct stat *st)
{
    return (int)syscall(SYS_newfstatat, AT_FDCWD, path, st, AT_SYMLINK_NOFOLLOW);
}

static void *runtime_symbol(void *handle, struct link_map *map, const char *name)
{
    Dl_info info;
    void *owner = NULL;
    void *symbol = dlsym(handle, name);
    if (symbol == NULL || dladdr1(symbol, &info, &owner, RTLD_DL_LINKMAP) == 0 ||
        owner != map) {
        fprintf(stderr, "runtime-owned symbol not found: %s\n", name);
        return NULL;
    }
    return symbol;
}

int main(int argc, char **argv)
{
    struct stat st;
    struct link_map *map = NULL;
    void *handle;
    int (*hook_link)(const char *, const char *);
    int (*hook_unlink)(const char *);
    int (*hook_remove)(const char *);
    int (*hook_stat)(const char *, struct stat *);
    int (*hook_renameat)(int, const char *, int, const char *);

    if (argc != 5 || chdir(argv[1]) != 0) { perror("setup cwd"); return 2; }
    if (setenv("BXROOT_LINK2SYMLINK", "1", 1) != 0 ||
        setenv("BXROOT_L2S_DIR", argv[2], 1) != 0 ||
        setenv("BXROOT_ROOTFS", "/", 1) != 0) {
        perror("setenv l2s config"); return 2;
    }
    handle = dlopen(argv[4], RTLD_NOW | RTLD_LOCAL);
    if (handle == NULL || dlinfo(handle, RTLD_DI_LINKMAP, &map) != 0 || map == NULL) {
        fprintf(stderr, "runtime dlopen failed: %s\n", dlerror()); return 2;
    }
    hook_link = (int (*)(const char *, const char *))runtime_symbol(handle, map, "link");
    hook_unlink = (int (*)(const char *))runtime_symbol(handle, map, "unlink");
    hook_remove = (int (*)(const char *))runtime_symbol(handle, map, "remove");
    hook_stat = (int (*)(const char *, struct stat *))runtime_symbol(handle, map, "stat");
    hook_renameat = (int (*)(int, const char *, int, const char *))runtime_symbol(handle, map, "renameat");
    if (hook_link == NULL || hook_unlink == NULL || hook_remove == NULL ||
        hook_stat == NULL || hook_renameat == NULL) return 1;
    int (*enabled_fn)(void) = (int (*)(void))runtime_symbol(handle, map, "l2s_rt_enabled");
    int (*txn_lock_fn)(void) = (int (*)(void))runtime_symbol(handle, map, "bxroot_l2s_transaction_lock");
    int (*txn_unlock_fn)(void) = (int (*)(void))runtime_symbol(handle, map, "bxroot_l2s_transaction_unlock");
    if (enabled_fn == NULL || txn_lock_fn == NULL || txn_unlock_fn == NULL || !enabled_fn()) {
        fprintf(stderr, "l2s config not active\n"); return 1;
    }
    int txn_rc = txn_lock_fn();
    if (txn_rc != 1 || txn_unlock_fn() != 0) {
        fprintf(stderr, "transaction lock not active (rc=%d)\n", txn_rc); return 1;
    }

    char a[4096], b[4096], c[4096];
    if (snprintf(a, sizeof(a), "%s/a", argv[1]) >= (int)sizeof(a) ||
        snprintf(b, sizeof(b), "%s/b", argv[1]) >= (int)sizeof(b) ||
        snprintf(c, sizeof(c), "%s/c", argv[1]) >= (int)sizeof(c))
        return 2;
    FILE *f = fopen(a, "w");
    if (f == NULL || fputs("payload\n", f) < 0 || fclose(f) != 0) {
        perror("create source"); return 2;
    }
    if (hook_link(a, b) != 0 || hook_link(a, c) != 0) { perror("l2s hook link"); return 1; }
    if (physical_lstat(a, &st) != 0 || !S_ISLNK(st.st_mode)) {
        fprintf(stderr, "l2s hook did not publish symlink backing\n"); return 1;
    }
    if (hook_stat(a, &st) != 0 || st.st_nlink != 3) {
        fprintf(stderr, "bad fake nlink after links: %lu\n", (unsigned long)st.st_nlink); return 1;
    }
    if (hook_unlink(b) != 0 || check_payload(a, "payload\n") != 0 ||
        hook_unlink(a) != 0 || check_payload(c, "payload\n") != 0 ||
        hook_unlink(c) != 0) {
        perror("l2s unlink lifecycle"); return 1;
    }

    char remove_src[4096], remove_alias[4096];
    if (snprintf(remove_src, sizeof(remove_src), "%s/remove-src", argv[1]) >= (int)sizeof(remove_src) ||
        snprintf(remove_alias, sizeof(remove_alias), "%s/remove-alias", argv[1]) >= (int)sizeof(remove_alias))
        return 2;
    f = fopen(remove_src, "w");
    if (f == NULL || fputs("remove\n", f) < 0 || fclose(f) != 0 ||
        hook_link(remove_src, remove_alias) != 0 || hook_remove(remove_alias) != 0 ||
        check_payload(remove_src, "remove\n") != 0 ||
        hook_stat(remove_src, &st) != 0 || st.st_nlink != 1 || hook_remove(remove_src) != 0) {
        perror("l2s remove lifecycle"); return 1;
    }

    char empty_dir[4096], nonempty_dir[4096], child_file[4096];
    char dangling[4096], dir_target[4096], dir_link[4096];
    if (snprintf(empty_dir, sizeof(empty_dir), "%s/remove-empty-dir", argv[1]) >= (int)sizeof(empty_dir) ||
        snprintf(nonempty_dir, sizeof(nonempty_dir), "%s/remove-nonempty-dir", argv[1]) >= (int)sizeof(nonempty_dir) ||
        snprintf(child_file, sizeof(child_file), "%s/remove-nonempty-dir/child", argv[1]) >= (int)sizeof(child_file) ||
        snprintf(dangling, sizeof(dangling), "%s/remove-dangling", argv[1]) >= (int)sizeof(dangling) ||
        snprintf(dir_target, sizeof(dir_target), "%s/remove-dir-target", argv[1]) >= (int)sizeof(dir_target) ||
        snprintf(dir_link, sizeof(dir_link), "%s/remove-dir-link", argv[1]) >= (int)sizeof(dir_link))
        return 2;
    if (mkdir(empty_dir, 0700) != 0 || hook_remove(empty_dir) != 0 ||
        mkdir(nonempty_dir, 0700) != 0 ||
        (f = fopen(child_file, "w")) == NULL || fclose(f) != 0 ||
        hook_remove(nonempty_dir) == 0 || errno != ENOTEMPTY || unlink(child_file) != 0 ||
        rmdir(nonempty_dir) != 0 || symlink("missing-target", dangling) != 0 ||
        hook_remove(dangling) != 0 || mkdir(dir_target, 0700) != 0 ||
        symlink(dir_target, dir_link) != 0 || hook_remove(dir_link) != 0 ||
        stat(dir_target, &st) != 0 || !S_ISDIR(st.st_mode) || rmdir(dir_target) != 0) {
        perror("remove POSIX dispatch"); return 1;
    }
    errno = 0;
    if (hook_remove("missing-remove-entry") == 0 || errno != ENOENT) {
        fprintf(stderr, "remove missing entry returned unexpected result/errno\n"); return 1;
    }

    f = fopen("bad-dirfd-source", "w");
    if (f == NULL || fputs("untouched\n", f) < 0 || fclose(f) != 0) return 2;
    errno = 0;
    if (hook_renameat(-1, "bad-dirfd-source", AT_FDCWD, "bad-dirfd-dest") == 0 ||
        errno != EBADF || access("bad-dirfd-dest", F_OK) == 0 ||
        hook_stat("bad-dirfd-source", &st) != 0 ||
        check_payload("bad-dirfd-source", "untouched\n") != 0) {
        fprintf(stderr, "renameat invalid dirfd was not passed through safely\n"); return 1;
    }
    if (unlink("bad-dirfd-source") != 0) return 2;

    /* Fork before taking the transaction lock: same-thread fork while locked
     * is deliberately unsupported. The child calls the actual runtime hook. */
    char race_src[4096], race_dst[4096];
    if (snprintf(race_src, sizeof(race_src), "%s/race-src", argv[1]) >= (int)sizeof(race_src) ||
        snprintf(race_dst, sizeof(race_dst), "%s/race-dst", argv[1]) >= (int)sizeof(race_dst))
        return 2;
    f = fopen(race_src, "w");
    if (f == NULL || fputs("race\n", f) < 0 || fclose(f) != 0) return 2;
    int ready_pipe[2], go_pipe[2], result_pipe[2];
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR || atexit(cleanup_race_child) != 0) return 2;
    if (pipe(ready_pipe) || pipe(go_pipe) || pipe(result_pipe)) { perror("pipes"); return 2; }
    pid_t child = fork();
    if (child < 0) { perror("fork"); return 2; }
    if (child == 0) {
        char ready = 'R', go;
        int child_rc;
        close(ready_pipe[0]); close(go_pipe[1]); close(result_pipe[0]);
        if (io_full(ready_pipe[1], &ready, 1, 1) != 0 ||
            io_full(go_pipe[0], &go, 1, 0) != 0 || go != 'G') _exit(10);
        ready = 'A';
        if (io_full(ready_pipe[1], &ready, 1, 1) != 0) _exit(11);
        child_rc = hook_link(race_src, race_dst);
        if (io_full(result_pipe[1], &child_rc, sizeof(child_rc), 1) != 0) _exit(12);
        _exit(child_rc == 0 ? 0 : 13);
    }
    race_child = child;
    close(ready_pipe[1]); close(go_pipe[0]); close(result_pipe[1]);
    char ready;
    if (io_full(ready_pipe[0], &ready, 1, 0) != 0 || ready != 'R') return 2;
    if (txn_lock_fn() != 1) return 1;
    char go = 'G';
    if (io_full(go_pipe[1], &go, 1, 1) != 0 ||
        io_full(ready_pipe[0], &ready, 1, 0) != 0 || ready != 'A') {
        fprintf(stderr, "hook child did not acknowledge start\n"); return 1;
    }
    close(go_pipe[1]); close(ready_pipe[0]);
    struct pollfd pfd = { .fd = result_pipe[0], .events = POLLIN };
    int events = poll(&pfd, 1, 100);
    int child_rc = -1;
    if (events < 0) { perror("poll hook child before unlock"); return 1; }
    if (events > 0) {
        if ((pfd.revents & POLLIN) && io_full(result_pipe[0], &child_rc, sizeof(child_rc), 0) == 0)
            fprintf(stderr, "child hook returned while transaction lock was held (rc=%d)\n", child_rc);
        else
            fprintf(stderr, "child result pipe failed before unlock (revents=%#x)\n",
                    (unsigned int)pfd.revents);
        return 1;
    }
    if (txn_unlock_fn() != 0) return 1;
    if (io_full(result_pipe[0], &child_rc, sizeof(child_rc), 0) != 0 || child_rc != 0)
        return 1;
    close(result_pipe[0]);
    int status;
    pid_t waited = waitpid_retry(child, &status, 0);
    if (waited == child) race_child = -1;
    if (waited != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return 1;
    if (physical_lstat(race_src, &st) != 0 || !S_ISLNK(st.st_mode) ||
        hook_unlink(race_dst) != 0 || hook_unlink(race_src) != 0)
        return 1;

    if (stat(argv[3], &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 0077) != 0) {
        fprintf(stderr, "transaction lock inode missing or unsafe\n"); return 1;
    }
    puts("L2S_PRELOAD_TRANSACTION_PASS");
    return 0;
}
