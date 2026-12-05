/*
 * static_exec.h —— 进程内装载并执行无 PT_INTERP 的静态 ELF
 *
 * 设计与边界见 static_exec.c 文件头。
 */
#ifndef BXROOT_STATIC_EXEC_H
#define BXROOT_STATIC_EXEC_H

/*
 * host 为**已翻译的宿主路径**；argv0 非空时替换新程序的 argv[0]（guest 视角，
 * 与 execve 不改 argv[0] 的语义一致）；envp 原样成为新程序的环境。
 * 成功不返回；在旧映像和信号状态仍可继续使用时，失败返回 -1 并置 errno，
 * 调用方可回退到 stub-loader。拆除旧映像后，或信号状态无法恢复时，失败
 * 将终止当前进程而不是回到调用方。多线程或无法解决的地址冲突可回退。
 */
int px_static_exec(const char *host, const char *argv0,
                   char *const argv[], char *const envp[]);

#endif /* BXROOT_STATIC_EXEC_H */
