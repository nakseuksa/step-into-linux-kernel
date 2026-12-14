/*
 * fork_zombie_obs.c - 观察 fork() 写时复制地址现象与短暂僵尸态 (TASK_ZOMBIE)
 * 对应课程: docs/ch02-process-and-sched/02-2-fork-exec-and-exit.md
 *
 * 编译运行: make -C examples test
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_shared_val = 100;

static void print_proc_state(pid_t pid, const char *label)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
    FILE *fp = fopen(path, "r");
    if (!fp) {
        printf("  [%s] 无法打开 %s（进程已被回收）\n", label, path);
        return;
    }
    char line[256];
    printf("  [%s] 读取 %s 关键字段:\n", label, path);
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "Name:", 5) == 0 ||
            strncmp(line, "State:", 6) == 0 ||
            strncmp(line, "Tgid:", 5) == 0 ||
            strncmp(line, "Pid:", 4) == 0 ||
            strncmp(line, "PPid:", 5) == 0) {
            printf("    %s", line);
        }
    }
    fclose(fp);
}

int main(void)
{
    int pipefd[2];
    if (pipe(pipefd) != 0) {
        perror("pipe");
        return EXIT_FAILURE;
    }

    printf("=== 1. fork() 前父进程状态 ===\n");
    printf("Parent PID=%d, &g_shared_val=%p, g_shared_val=%d\n",
           (int)getpid(), (void *)&g_shared_val, g_shared_val);

    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return EXIT_FAILURE;
    }

    if (pid == 0) {
        /* 子进程：修改全局变量触发写时复制 (COW) */
        close(pipefd[0]);
        g_shared_val = 200;
        printf("\n=== 2. 子进程修改变量触发 COW ===\n");
        printf("Child  PID=%d, PPID=%d, &g_shared_val=%p, g_shared_val=%d\n",
               (int)getpid(), (int)getppid(), (void *)&g_shared_val, g_shared_val);
        char sig = '1';
        if (write(pipefd[1], &sig, 1) != 1) {
            _exit(EXIT_FAILURE);
        }
        close(pipefd[1]);
        /* 立刻退出，在父进程 waitpid 前进入 Z (zombie) 状态 */
        _exit(0);
    }

    /* 父进程 */
    close(pipefd[1]);
    char buf = 0;
    if (read(pipefd[0], &buf, 1) != 1) {
        perror("read");
    }
    close(pipefd[0]);

    /* 稍等片刻让子进程完成 do_exit() 进入 Z 状态 */
    usleep(50000);

    printf("\n=== 3. 父进程侧观察：虚拟地址相同但值完全隔离 ===\n");
    printf("Parent PID=%d, &g_shared_val=%p, g_shared_val=%d (未被子进程覆盖)\n",
           (int)getpid(), (void *)&g_shared_val, g_shared_val);

    printf("\n=== 4. 回收前观察短暂僵尸态 (State: Z) ===\n");
    print_proc_state(pid, "waitpid 前");

    int status = 0;
    if (waitpid(pid, &status, 0) != pid) {
        perror("waitpid");
        return EXIT_FAILURE;
    }

    printf("\n=== 5. waitpid() 回收僵尸进程后 ===\n");
    printf("子进程退出码: %d\n", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    print_proc_state(pid, "waitpid 后");

    if (g_shared_val != 100) {
        fprintf(stderr, "ERROR: COW isolation broken!\n");
        return EXIT_FAILURE;
    }

    printf("[PASS] fork() COW 与僵尸态生命周期观察完成！\n");
    return EXIT_SUCCESS;
}
