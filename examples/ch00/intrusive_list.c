/*
 * intrusive_list.c - 用户态复刻 Linux 2.6 侵入式双向链表与 container_of 宏
 * 对应课程: docs/ch00-onboarding/00-2-intrusive-data-structures.md
 *
 * 编译运行: make -C examples test
 */

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 经典 Linux 2.6 container_of 宏（利用 GNU C typeof 做类型安全检查） */
#define my_container_of(ptr, type, member) ({                  \
    const typeof(((type *)0)->member) *__mptr = (ptr);         \
    (type *)((char *)__mptr - offsetof(type, member));         \
})

struct list_head {
    struct list_head *next, *prev;
};

#define LIST_HEAD_INIT(name) { &(name), &(name) }
#define LIST_HEAD(name) \
    struct list_head name = LIST_HEAD_INIT(name)

static inline void INIT_LIST_HEAD(struct list_head *list)
{
    list->next = list;
    list->prev = list;
}

static inline void __list_add(struct list_head *new_entry,
                              struct list_head *prev,
                              struct list_head *next)
{
    next->prev = new_entry;
    new_entry->next = next;
    new_entry->prev = prev;
    prev->next = new_entry;
}

static inline void list_add_tail(struct list_head *new_entry,
                                 struct list_head *head)
{
    __list_add(new_entry, head->prev, head);
}

static inline void __list_del(struct list_head *prev, struct list_head *next)
{
    next->prev = prev;
    prev->next = next;
}

static inline void list_del(struct list_head *entry)
{
    __list_del(entry->prev, entry->next);
    entry->next = NULL;
    entry->prev = NULL;
}

static inline int list_empty(const struct list_head *head)
{
    return head->next == head;
}

#define list_entry(ptr, type, member) \
    my_container_of(ptr, type, member)

#define list_for_each_entry(pos, head, member)                         \
    for (pos = list_entry((head)->next, typeof(*pos), member);         \
         &pos->member != (head);                                       \
         pos = list_entry(pos->member.next, typeof(*pos), member))

#define list_for_each_entry_safe(pos, n, head, member)                 \
    for (pos = list_entry((head)->next, typeof(*pos), member),         \
         n = list_entry(pos->member.next, typeof(*pos), member);       \
         &pos->member != (head);                                       \
         pos = n, n = list_entry(n->member.next, typeof(*n), member))

/* 模拟极简版 task_struct：同一个对象可以同时挂在多条链表上 */
struct mini_task {
    int pid;
    char comm[16];
    int prio;
    struct list_head tasks;    /* 挂入全局进程链表 */
    struct list_head run_list; /* 挂入运行队列链表 */
};

static struct mini_task *create_task(int pid, const char *comm, int prio)
{
    struct mini_task *t = (struct mini_task *)calloc(1, sizeof(*t));
    if (!t) {
        perror("calloc");
        exit(EXIT_FAILURE);
    }
    t->pid = pid;
    snprintf(t->comm, sizeof(t->comm), "%s", comm);
    t->prio = prio;
    INIT_LIST_HEAD(&t->tasks);
    INIT_LIST_HEAD(&t->run_list);
    return t;
}

int main(void)
{
    LIST_HEAD(all_tasks);
    LIST_HEAD(run_queue);

    struct mini_task *t1 = create_task(1, "init", 120);
    struct mini_task *t2 = create_task(42, "bash", 120);
    struct mini_task *t3 = create_task(99, "sshd", 115);

    list_add_tail(&t1->tasks, &all_tasks);
    list_add_tail(&t2->tasks, &all_tasks);
    list_add_tail(&t3->tasks, &all_tasks);

    /* 只有 bash 和 sshd 进入运行队列 */
    list_add_tail(&t2->run_list, &run_queue);
    list_add_tail(&t3->run_list, &run_queue);

    printf("=== 1. 结构体成员偏移量观察 ===\n");
    printf("offsetof(mini_task, tasks)    = %zu 字节\n",
           offsetof(struct mini_task, tasks));
    printf("offsetof(mini_task, run_list) = %zu 字节\n",
           offsetof(struct mini_task, run_list));
    printf("t2 起始地址=%p, &t2->run_list=%p, container_of 反推=%p\n",
           (void *)t2, (void *)&t2->run_list,
           (void *)my_container_of(&t2->run_list, struct mini_task, run_list));

    printf("\n=== 2. 遍历全局进程链表 (all_tasks) ===\n");
    struct mini_task *pos, *tmp;
    int all_count = 0;
    list_for_each_entry(pos, &all_tasks, tasks) {
        printf("  [all_tasks] pid=%d comm=%s prio=%d\n",
               pos->pid, pos->comm, pos->prio);
        all_count++;
    }

    printf("\n=== 3. 遍历运行队列 (run_queue) ===\n");
    int rq_count = 0;
    list_for_each_entry(pos, &run_queue, run_list) {
        printf("  [run_queue] pid=%d comm=%s prio=%d\n",
               pos->pid, pos->comm, pos->prio);
        rq_count++;
    }

    if (all_count != 3 || rq_count != 2) {
        fprintf(stderr, "ERROR: unexpected counts all=%d rq=%d\n",
                all_count, rq_count);
        return EXIT_FAILURE;
    }

    printf("\n=== 4. 安全删除并释放全部节点 (list_for_each_entry_safe) ===\n");
    list_for_each_entry_safe(pos, tmp, &run_queue, run_list) {
        list_del(&pos->run_list);
    }
    list_for_each_entry_safe(pos, tmp, &all_tasks, tasks) {
        printf("  释放 pid=%d (%s)\n", pos->pid, pos->comm);
        list_del(&pos->tasks);
        free(pos);
    }

    if (!list_empty(&all_tasks) || !list_empty(&run_queue)) {
        fprintf(stderr, "ERROR: lists should be empty after cleanup\n");
        return EXIT_FAILURE;
    }

    printf("[PASS] 侵入式链表与 container_of 验证通过！\n");
    return EXIT_SUCCESS;
}
