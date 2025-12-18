#ifndef MEMPOOL_H
#define MEMPOOL_H
 
#include <stddef.h>
 
#define DENABLE_MEM0POOL     1
 
// 初始化内存池
int pool_init(size_t initial_bytes);
 
// 销毁内存池，释放所有内存
void pool_destroy(void);
 
// 分配 n 字节
// 如果 n <= 最大 class 则从池中分配，否则回退到 malloc
void *pool_alloc(size_t n);
 
// 释放：必须传入当初分配时的 size
// 如果来源于 pool，则回收，否则调用 free
void pool_free(void *p, size_t n);
 
// 在 pool 中拷贝字符串
char *pool_strdup(const char *s);
 
// 获取单个小块默认 block 大小
size_t pool_block_size(void);
 
// 返回池子大致容量，用于简单统计
size_t pool_capacity(void);
 
 
#endif // MEMPOOL_H