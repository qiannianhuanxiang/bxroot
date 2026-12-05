#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../../src/runtime/sysvshm.c"
#include "../bx_tmpdir.h"

#define REQUIRE(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "FAIL line=%d: %s (errno=%d)\n", __LINE__, #expr, errno); \
        goto out; \
    } \
} while (0)

int main(void)
{
    char root[PATH_MAX], path[PATH_MAX], moved[PATH_MAX];
    struct stat path_st, anchor_st;
    int root_created = 0, path_created = 0, moved_created = 0;
    int anchor, rc = 1;

    REQUIRE(bx_tmppath(root, sizeof root, "bxroot-shm-anchor-XXXXXX") == 0);
    REQUIRE(mkdtemp(root) != NULL);
    root_created = 1;
    {
        int n = snprintf(path, sizeof path, "%s/shm", root);
        REQUIRE(n >= 0 && (size_t)n < sizeof path);
        n = snprintf(moved, sizeof moved, "%s/shm-old", root);
        REQUIRE(n >= 0 && (size_t)n < sizeof moved);
    }

    /* This fixture owns the entire temporary tree and only uses its children. */
    REQUIRE(mkdir(path, 0700) == 0);
    path_created = 1;
    REQUIRE(chmod(path, 0600) == 0);
    REQUIRE(bxroot_sysvshm_init(path) < 0); /* missing owner rwx must be rejected */
    REQUIRE(chmod(path, 0700) == 0);
    REQUIRE(bxroot_sysvshm_init(path) == 0);
    REQUIRE(shm_anchor_valid());

    REQUIRE(chmod(path, 0600) == 0);
    REQUIRE(bxroot_sysvshm_anchor_fd() < 0);
    REQUIRE(!shm_anchor_valid());
    REQUIRE(chmod(path, 0700) == 0);
    REQUIRE(shm_anchor_valid());

    REQUIRE(rename(path, moved) == 0);
    path_created = 0;
    moved_created = 1;
    REQUIRE(mkdir(path, 0700) == 0);
    path_created = 1;
    REQUIRE(chmod(path, 0600) == 0);
    REQUIRE(!shm_anchor_valid()); /* path inode no longer matches cached dirfd */
    REQUIRE(shm_mkdir() < 0);     /* replacement is not owner-rwx usable yet */
    REQUIRE(chmod(path, 0700) == 0);
    REQUIRE(shm_mkdir() == 0);    /* refresh the anchor to the replacement */
    REQUIRE(shm_anchor_valid());

    anchor = bxroot_sysvshm_anchor_fd();
    REQUIRE(anchor >= 0);
    REQUIRE(stat(path, &path_st) == 0);
    REQUIRE(fstat(anchor, &anchor_st) == 0);
    REQUIRE(path_st.st_dev == anchor_st.st_dev && path_st.st_ino == anchor_st.st_ino);

    puts("SHM_ANCHOR_IDENTITY_PASS");
    rc = 0;
out:
    if (g_shm_dirfd >= 0) {
        close((int)g_shm_dirfd);
        g_shm_dirfd = -1;
    }
    if (path_created)
        (void)rmdir(path);
    if (moved_created)
        (void)rmdir(moved);
    if (root_created)
        (void)rmdir(root);
    return rc;
}
