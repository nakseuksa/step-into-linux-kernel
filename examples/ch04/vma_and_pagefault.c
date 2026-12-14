/*
 * vma_and_pagefault.c - 观察 /proc/self/maps VMA 布局与按需调页 (Demand Paging)
 * 对应课程: docs/ch04-virtual-memory/04-1-mm-struct-and-vma.md
 *          docs/ch04-virtual-memory/04-3-page-fault-handler.md
 *
 * 编译运行: make -C examples test
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

static int g_data_var = 42;
static int g_bss_var;

static long get_minor_faults(void)
{
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0) {
        perror("getrusage");
        exit(EXIT_FAILURE);
    }
    return ru.ru_minflt;
}

static void print_maps_preview(void)
{
    FILE *fp = fopen("/proc/self/maps", "r");
    if (!fp) {
        perror("fopen /proc/self/maps");
        return;
    }
    char line[512];
    int count = 0;
    printf("=== 1. /proc/self/maps 前 12 条 VMA 节选 ===\n");
    while (fgets(line, sizeof(line), fp) && count < 12) {
        printf("  %s", line);
        count++;
    }
    fclose(fp);
}

int main(void)
{
    int stack_var = 7;
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) {
        page_size = 4096;
    }

    print_maps_preview();

    printf("\n=== 2. 进程虚拟地址空间各区域锚点 ===\n");
    printf("  代码段 (main)       : %p\n", (void *)(uintptr_t)main);
    printf("  数据段 (g_data_var) : %p\n", (void *)&g_data_var);
    printf("  BSS 段 (g_bss_var)  : %p\n", (void *)&g_bss_var);
    printf("  用户栈 (stack_var)  : %p\n", (void *)&stack_var);

    /* 申请 16 MiB 匿名映射（4096 个 4KB 页） */
    const size_t num_pages = 4096;
    const size_t alloc_size = num_pages * (size_t)page_size;

    long flt_before_mmap = get_minor_faults();
    char *buf = (char *)mmap(NULL, alloc_size, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (buf == MAP_FAILED) {
        perror("mmap");
        return EXIT_FAILURE;
    }
    long flt_after_mmap = get_minor_faults();

    printf("\n=== 3. 验证按需调页 (Demand Paging / Minor Page Fault) ===\n");
    printf("  mmap 匿名映射首地址 : %p (大小 %zu MiB, %zu 页)\n",
           (void *)buf, alloc_size / (1024 * 1024), num_pages);
    printf("  仅调用 mmap() 产生缺页次数  : %ld (内核只建 VMA，几乎不分配物理页)\n",
           flt_after_mmap - flt_before_mmap);

    /* 逐页写入 1 字节，迫使内核为每一页触发一次缺页异常并建立页表映射 */
    for (size_t i = 0; i < num_pages; i++) {
        buf[i * (size_t)page_size] = (char)(i & 0xff);
    }
    long flt_after_touch = get_minor_faults();
    long touch_faults = flt_after_touch - flt_after_mmap;

    printf("  逐页写入 %zu 页后新增缺页 : %ld 次\n", num_pages, touch_faults);

    munmap(buf, alloc_size);

    /* 允许透明大页(THP)或预取带来少量波动，但必须显著增长 */
    if (touch_faults <= 0) {
        fprintf(stderr, "ERROR: expected minor page faults after touching pages\n");
        return EXIT_FAILURE;
    }

    printf("[PASS] VMA 布局与按需调页缺页观测验证通过！\n");
    return EXIT_SUCCESS;
}
