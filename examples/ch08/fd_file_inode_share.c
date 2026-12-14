/*
 * fd_file_inode_share.c - 验证 VFS 三层关系：fd 表 -> struct file -> struct inode
 * 对应课程: docs/ch08-vfs/08-1-vfs-four-core-objects.md
 *
 * 编译运行: make -C examples test
 */

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
    char tmpl[] = "/tmp/vfs_demo_XXXXXX";
    int fd1 = mkstemp(tmpl);
    if (fd1 < 0) {
        perror("mkstemp");
        return EXIT_FAILURE;
    }

    const char *content = "0123456789ABCDEF";
    if (write(fd1, content, strlen(content)) != (ssize_t)strlen(content)) {
        perror("write");
        unlink(tmpl);
        return EXIT_FAILURE;
    }
    lseek(fd1, 0, SEEK_SET);

    /* 1. dup() 创建新 fd，但与 fd1 指向同一个内核 struct file 对象 */
    int fd_dup = dup(fd1);
    /* 2. 再次 open() 同路径，创建全新的 struct file 对象，但指向同一个 struct inode */
    int fd_new = open(tmpl, O_RDONLY);
    if (fd_dup < 0 || fd_new < 0) {
        perror("dup/open");
        unlink(tmpl);
        return EXIT_FAILURE;
    }

    struct stat st1, st_new;
    fstat(fd1, &st1);
    fstat(fd_new, &st_new);

    printf("=== 1. 验证两个独立 open() 共享同一个 inode ===\n");
    printf("  fd1    (%d) -> ino=%lu\n", fd1, (unsigned long)st1.st_ino);
    printf("  fd_new (%d) -> ino=%lu\n", fd_new, (unsigned long)st_new.st_ino);

    char buf[5] = {0};
    if (read(fd1, buf, 4) != 4) {
        perror("read fd1");
        unlink(tmpl);
        return EXIT_FAILURE;
    }
    printf("\n=== 2. 通过 fd1 读取前 4 字节: \"%s\" ===\n", buf);

    off_t pos_fd1 = lseek(fd1, 0, SEEK_CUR);
    off_t pos_dup = lseek(fd_dup, 0, SEEK_CUR);
    off_t pos_new = lseek(fd_new, 0, SEEK_CUR);

    printf("  fd1    当前偏移量 f_pos = %ld\n", (long)pos_fd1);
    printf("  fd_dup 当前偏移量 f_pos = %ld (与 fd1 联动：共享同一 struct file!)\n",
           (long)pos_dup);
    printf("  fd_new 当前偏移量 f_pos = %ld (独立为 0：各自拥有 struct file!)\n",
           (long)pos_new);

    close(fd1);
    close(fd_dup);
    close(fd_new);
    unlink(tmpl);

    if (st1.st_ino != st_new.st_ino || pos_fd1 != 4 || pos_dup != 4 || pos_new != 0) {
        fprintf(stderr, "ERROR: VFS file/inode sharing assertion failed!\n");
        return EXIT_FAILURE;
    }

    printf("[PASS] VFS fd -> struct file -> struct inode 层次关系验证通过！\n");
    return EXIT_SUCCESS;
}
