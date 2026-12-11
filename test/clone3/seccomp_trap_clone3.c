/*
 * seccomp_trap_clone3.c —— Android 11-14 SECCOMP_RET_TRAP(clone3=435) 对抗性探针
 *
 * 与 test/clone3/seccomp_block_clone3.c 的关键区别：
 *   - seccomp_block_clone3.c 返回 SECCOMP_RET_ERRNO(ENOSYS)，glibc 可直接回退；
 *   - Android 11-14 (API 30-34) bionic seccomp_policy.cpp 对不在白名单内的
 *     clone3(435) 返回的是 **SECCOMP_RET_TRAP**！
 *   - glibc 2.39 的 pthread_create() 在调用内联 __clone3(435) 之前会先用内联
 *     rt_sigprocmask 屏蔽全部信号（含 SIGSYS），因此 SECCOMP_RET_TRAP 会触发内核
 *     force_sig_seccomp() 绕过用户态 SIGSYS 处理器直接杀进程（exit=159 = 128+31）。
 *
 * 本包装器模拟 Android 11-14 对 99(set_robust_list) / 293(rseq) / 425-427(io_uring)
 * / 435(clone3) 的 SECCOMP_RET_TRAP 拦截，再 execv 目标程序以保留过滤器。
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <unistd.h>
#include <sys/prctl.h>
#include <linux/filter.h>
#include <linux/seccomp.h>

int main(int argc, char **argv)
{
    struct sock_filter filt[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 435 /* clone3 */,           5, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 99  /* set_robust_list */,  4, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 293 /* rseq */,             3, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 425 /* io_uring_setup */,   2, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 426 /* io_uring_enter */,   1, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 427 /* io_uring_register */,0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog = {
        .len = (unsigned short)(sizeof(filt) / sizeof(filt[0])),
        .filter = filt,
    };

    if (argc < 2) {
        fprintf(stderr, "用法: %s <prog> [args...]\n", argv[0]);
        return 2;
    }
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        perror("PR_SET_NO_NEW_PRIVS");
        return 125;
    }
    if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0) {
        perror("PR_SET_SECCOMP");
        return 125;
    }
    execv(argv[1], &argv[1]);
    perror("execv");
    return 126;
}
