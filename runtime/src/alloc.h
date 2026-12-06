/* 用户态分配器：唯一的职责是把"要内存"翻译成内核的 MEMORY_CREATE + MEMORY_MAP。
 *
 * 内核只做物理资源仲裁——给它多少页就是多少页，没有空头支票。所以这里的每个指针
 * 背后都有真实物理页，要不到就返回 NULL；不预留、不 overcommit、不指望 oom_killer。
 * 策略全在这一层：块大小、大小类、归还时机、软上限。
 */
#ifndef ONES_RUNTIME_ALLOC_H
#define ONES_RUNTIME_ALLOC_H

#include <stdint.h>

typedef struct {
    uint64_t requested;     /* 累计向分配器要的字节 */
    uint64_t committed;     /* 已向内核要到的页字节（真实物理） */
    uint64_t in_use;        /* 已交出去还没还的字节 */
    uint64_t peak_in_use;
    uint64_t limit;         /* committed 的软上限，超了返回 NULL */
    uint64_t chunks;        /* 建立过几个 chunk / 大块对象 */
} ones_alloc_stats_t;

void *ones_allocate(uint64_t bytes, uint64_t alignment);
void ones_release(void *pointer);
void ones_alloc_set_limit(uint64_t bytes);
void ones_alloc_get_stats(ones_alloc_stats_t *out);

#endif
