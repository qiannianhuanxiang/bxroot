#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "proc.h"

static int initialized;
int bxroot_workdir_initialized(void) { return initialized; }

static int check(int ready, int expect_marker)
{
    char *const child[] = {"BXLAB_TEST=kept", "PWD=/fixture/subdir", NULL};
    px_envout out = {0};
    initialized = ready;
    if (px_runtime_build_env(child, &out) != 0)
        return 1;
    size_t count = 0;
    int original = 0, pwd = 0, wrong = 0;
    for (char **item = out.v; *item; item++) {
        if (strncmp(*item, "BXROOT_WORKDIR_DONE=", sizeof("BXROOT_WORKDIR_DONE=") - 1) == 0) {
            count++;
            if (strcmp(*item, "BXROOT_WORKDIR_DONE=1")) wrong = 1;
        }
        original |= strcmp(*item, "BXLAB_TEST=kept") == 0;
        pwd |= strcmp(*item, "PWD=/fixture/subdir") == 0;
    }
    px_env_dispose(&out);
    return wrong || !original || !pwd || count != (size_t)expect_marker || getenv("BXROOT_WORKDIR_DONE") != NULL;
}

int main(void)
{
    if (unsetenv("BXROOT_WORKDIR_DONE") != 0)
        return 2;
    if (!px_runtime_config()->have_preload) {
        fputs("fixture requires BXROOT_LD_PRELOAD at process start\n", stderr);
        return 2;
    }
    if (check(0, 0) || check(1, 1)) {
        fputs("WORKDIR_ENV_FAIL\n", stderr);
        return 1;
    }
    puts("WORKDIR_ENV_PASS");
    return 0;
}
