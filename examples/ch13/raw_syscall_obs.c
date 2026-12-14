/*
 * raw_syscall_obs.c - 绕过高级包装直接按系统调用号发起内核调用
 * 对应课程: docs/ch13-system-calls/13-1-syscall-entry-and-dispatch.md
 *
 * 编译运行: make -C examples test
 * 进阶观测: strace ./examples/bin/raw_syscall_obs
 */

#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(void)
{
    long pid_raw = syscall(SYS_getpid);
    long tid_raw = syscall(SYS_gettid);
    pid_t pid_libc = getpid();

    printf("=== 1. 直接按系统调用号发起 getpid / gettid ===\n");
    printf("  SYS_getpid = %ld -> 返回值 = %ld (glibc getpid() = %d)\n",
           (long)SYS_getpid, pid_raw, (int)pid_libc);
    printf("  SYS_gettid = %ld -> 返回值 = %ld\n",
           (long)SYS_gettid, tid_raw);

    printf("\n=== 2. 直接调用 SYS_write (%ld) 向标准输出写字节 ===\n",
           (long)SYS_write);
    const char *msg = "  [来自原始 SYS_write 系统调用的输出]\n";
    long written = syscall(SYS_write, STDOUT_FILENO, msg, strlen(msg));
    if (written != (long)strlen(msg)) {
        fprintf(stderr, "ERROR: SYS_write returned %ld (errno=%d)\n",
                written, errno);
        return EXIT_FAILURE;
    }

    printf("\n=== 3. 观察非法 fd 触发内核返回负错误码 (-EBADF) 并转为 errno ===\n");
    errno = 0;
    long bad = syscall(SYS_write, 9999, msg, strlen(msg));
    printf("  syscall(SYS_write, 9999, ...) 返回 %ld, errno=%d (%s)\n",
           bad, errno, strerror(errno));

    if (pid_raw != (long)pid_libc || bad != -1 || errno != EBADF) {
        fprintf(stderr, "ERROR: syscall observation assertions failed!\n");
        return EXIT_FAILURE;
    }

    printf("[PASS] 系统调用号分发与错误码返回约定验证通过！\n");
    return EXIT_SUCCESS;
}
