#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include "proc.h"
#pragma weak px_runtime_ledger
#pragma weak px_ledger_get
extern px_ledger *px_runtime_ledger(void);
extern int px_ledger_get(const px_ledger *, pid_t, px_entry_kind, px_procinfo *);
extern int bxroot_sysvshm_fork_begin(void) __attribute__((weak));
extern void bxroot_sysvshm_fork_end(void) __attribute__((weak));

static int child_has_state(px_ledger *ledger, pid_t child, px_life life)
{
    px_procinfo info = {0};
    return px_ledger_get(ledger, child, PX_ENTRY_PID, &info) == PX_OK &&
           info.life == life && info.tag == PX_TAG_FORK;
}

static int kernel_has_reaped(pid_t child)
{
    /* This uses the kernel wait4 path, not the named waitpid hook. */
    if (child <= 0)
        return 0;
    errno = 0;
    return syscall(SYS_wait4, (long)child, 0L, (long)WNOHANG, 0L, 0L, 0L) == -1 &&
           errno == ECHILD;
}

static int check_discarded_wait_status(px_ledger *ledger)
{
    pid_t child = fork(), waited;
    if (child == 0)
        _exit(75);
    if (child < 0) {
        perror("fork for waitpid(NULL)");
        return 1;
    }
    int live = child_has_state(ledger, child, PX_LIVE);
    do {
        waited = waitpid(child, NULL, 0);
    } while (waited < 0 && errno == EINTR);
    int reaped = child_has_state(ledger, child, PX_REAPED);
    int consumed = waited == child && kernel_has_reaped(child);
    if (waited != child) {
        pid_t cleanup;
        do { cleanup = waitpid(child, NULL, 0); } while (cleanup < 0 && errno == EINTR);
    }
    printf("AUTO_WAIT_NULL live=%d reaped=%d consumed=%d\n", live, reaped, consumed);
    return !(live && reaped && consumed);
}

static int check_waitid_selector(px_ledger *ledger, idtype_t kind, id_t id, const char *name)
{
    pid_t child = fork();
    if (child == 0)
        _exit(76);
    if (child < 0) {
        perror("fork for waitid");
        return 1;
    }
    siginfo_t info = {0};
    int rc, live = child_has_state(ledger, child, PX_LIVE);
    do {
        rc = waitid(kind, id, &info, WEXITED | WNOWAIT);
    } while (rc < 0 && errno == EINTR);
    int observed = rc == 0 && info.si_pid == child && info.si_code == CLD_EXITED &&
                   info.si_status == 76 && child_has_state(ledger, child, PX_LIVE);
    info = (siginfo_t){0};
    do {
        rc = waitid(kind, id, &info, WEXITED);
    } while (rc < 0 && errno == EINTR);
    int reaped = child_has_state(ledger, child, PX_REAPED);
    int consumed = rc == 0 && info.si_pid == child && info.si_code == CLD_EXITED &&
                   info.si_status == 76 && child != (pid_t)id && kernel_has_reaped(child);
    if (rc != 0 || info.si_pid != child) {
        pid_t cleanup;
        do { cleanup = waitpid(child, NULL, 0); } while (cleanup < 0 && errno == EINTR);
    }
    printf("AUTO_WAITID_%s live=%d observed=%d reaped=%d consumed=%d\n",
           name, live, observed, reaped, consumed);
    return !(live && observed && reaped && consumed);
}

int main(void) {
    if (!px_runtime_ledger || !px_ledger_get) {puts("NO_RUNTIME_LEDGER");return 2;}
    px_ledger *ledger=px_runtime_ledger();
    if(!ledger) {puts("NO_INITIALIZED_LEDGER");return 1;}
    if (!bxroot_sysvshm_fork_begin || !bxroot_sysvshm_fork_end) return 1;
    if (bxroot_sysvshm_fork_begin()!=0) return 1;
    errno=0;
    pid_t rejected=fork();
    int rejected_errno=errno;
    if(rejected==0)_exit(99);
    bxroot_sysvshm_fork_end();
    if(rejected>0){int st;waitpid(rejected,&st,0);return 1;}
    if(rejected!=-1 || rejected_errno!=EAGAIN)return 1;
    puts("AUTO_FORK_BUSY_GATE_EAGAIN");
    pid_t child=fork();
    if(child<0){perror("fork");return 1;}
    if(child==0){
        int ready=bxroot_sysvshm_fork_begin();
        if(ready==0)bxroot_sysvshm_fork_end();
        _exit(ready==0?73:74);
    }
    if(bxroot_sysvshm_fork_begin()!=0)return 1;
    bxroot_sysvshm_fork_end();
    px_procinfo before={0},after={0};
    int found=px_ledger_get(ledger,child,PX_ENTRY_PID,&before);
    int status=0; pid_t waited;
    do{waited=waitpid(child,&status,0);}while(waited<0&&errno==EINTR);
    int reaped=px_ledger_get(ledger,child,PX_ENTRY_PID,&after);
    printf("AUTO_FORK registered=%d live=%d tag=%u\n",found==PX_OK,found==PX_OK&&before.life==PX_LIVE,before.tag);
    printf("AUTO_WAIT waited=%d status=%d reaped=%d\n",waited==child,WIFEXITED(status)?WEXITSTATUS(status):-1,reaped==PX_OK&&after.life==PX_REAPED);
    if(found!=PX_OK||before.life!=PX_LIVE||before.tag!=PX_TAG_FORK||waited!=child||!WIFEXITED(status)||WEXITSTATUS(status)!=73||reaped!=PX_OK||after.life!=PX_REAPED)return 1;
    pid_t group = getpgrp();
    if (group <= 0)
        return 1;
    int failures = check_discarded_wait_status(ledger);
    failures |= check_waitid_selector(ledger, P_ALL, 0, "P_ALL");
    failures |= check_waitid_selector(ledger, P_PGID, (id_t)group, "P_PGID");
    if (failures)
        return 1;
    puts("NATIVE_CHAIN_FORK_WAIT_PASS");return 0;
}
