#ifndef MINISWITCH_COMMON_LIST_H
#define MINISWITCH_COMMON_LIST_H

#include <stddef.h>

/*
 * ============================================================================
 * Linux 内核风格侵入式双向循环链表 (网通/嵌入式 C 笔试超高频考点)
 *
 * 传统链表: 节点存 void *data，每次插入需要额外 malloc 节点，缓存局部性差。
 * 侵入式链表: 将 struct list_head 嵌入到业务结构体内部（如 FDB 表项、ARP 表项），
 *             通过 container_of 宏从链表指针反推出外层业务结构体首地址！
 * ============================================================================
 */

typedef struct list_head {
    struct list_head *next;
    struct list_head *prev;
} list_head_t;

/*
 * [笔试必背宏] container_of(ptr, type, member)
 * 已知结构体 type 中成员 member 的指针 ptr，求外层结构体 type 的起始地址：
 * 1. typeof(((type *)0)->member) *_mptr = (ptr); // 编译期类型安全检查
 * 2. offsetof(type, member) 计算 member 相对结构体首地址的字节偏移量
 * 3. (char *)_mptr - offset 得到外层结构体首地址（注意必须先转 char* 按单字节指针算术相减！）
 */
#ifndef container_of
#define container_of(ptr, type, member) ({                      \
    const typeof(((type *)0)->member) *__mptr = (ptr);          \
    (type *)((char *)__mptr - offsetof(type, member));          \
})
#endif

/* 静态初始化链表头（前驱和后继都指向自己，代表空链表） */
#define LIST_HEAD_INIT(name) { &(name), &(name) }
#define LIST_HEAD(name) \
    list_head_t name = LIST_HEAD_INIT(name)

/* 运行时初始化链表头 */
static inline void init_list_head(list_head_t *list)
{
    list->next = list;
    list->prev = list;
}

/* 内部辅助函数：在已知的 prev 和 next 之间插入 new_node */
static inline void __list_add(list_head_t *new_node,
                              list_head_t *prev,
                              list_head_t *next)
{
    next->prev = new_node;
    new_node->next = next;
    new_node->prev = prev;
    prev->next = new_node;
}

/* 头插法（适合实现栈或 LRU 最近访问移到表头） */
static inline void list_add(list_head_t *new_node, list_head_t *head)
{
    __list_add(new_node, head, head->next);
}

/* 尾插法（适合实现 FIFO 队列） */
static inline void list_add_tail(list_head_t *new_node, list_head_t *head)
{
    __list_add(new_node, head->prev, head);
}

/* 从链表摘除节点，并将指针置空以防野指针二次解引用 */
static inline void list_del(list_head_t *entry)
{
    entry->next->prev = entry->prev;
    entry->prev->next = entry->next;
    entry->next = NULL;
    entry->prev = NULL;
}

/* 判断链表是否为空 */
static inline int list_empty(const list_head_t *head)
{
    return head->next == head;
}

/* 获取链表节点对应的业务结构体指针 */
#define list_entry(ptr, type, member) \
    container_of(ptr, type, member)

/* 只读遍历业务结构体（注意：遍历过程中严禁删除当前节点！） */
#define list_for_each_entry(pos, head, member)                          \
    for (pos = list_entry((head)->next, typeof(*pos), member);          \
         &pos->member != (head);                                        \
         pos = list_entry(pos->member.next, typeof(*pos), member))

/*
 * [笔试高频坑点] 安全遍历并支持中途删除节点（如扫描老化过期 MAC 表项）：
 * 必须用临时指针 n 提前保存下一个节点，否则 free(pos) 后访问 pos->member.next 会触发 Use-After-Free！
 */
#define list_for_each_entry_safe(pos, n, head, member)                  \
    for (pos = list_entry((head)->next, typeof(*pos), member),          \
         n = list_entry(pos->member.next, typeof(*pos), member);        \
         &pos->member != (head);                                        \
         pos = n, n = list_entry(n->member.next, typeof(*n), member))

#endif /* MINISWITCH_COMMON_LIST_H */
