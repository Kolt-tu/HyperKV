#define _POSIX_C_SOURCE 200809L
#include "mempool.h"
 
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <pthread.h>
#include <unistd.h>
#include <errno.h>
 
/*
 分级内存池：
  多个 size class ：64，128，256，512
  每个 calss 有自己的 chunk 链表和全局 free_list ，带锁
  每个线程维护一个无锁的本地 cache
  超过最大 class 大小直接使用 malloc ，注册到 large_list 统一管理
*/
 
// 多级配置  小对象大小
static const size_t size_classses[] = {64, 128, 256, 512};
#define NUM_CLASSES (sizeof(size_classses)/sizeof(size_classses[0]))
 
// 每次为 class 分配块的数量
#define BLOCKS_PER_CHUNK_DEFAULT 4096
// 每个线程本地 cache 的最大条目数量
#define THREAD_LOCAL_CACHE_LIMIT 64
 
// 小块的自由链表节点
typedef struct free_node{
    struct free_node *next;
}free_node;
 
// chunk 结构，一大块连续内存，划分成 blocks
typedef struct chunk{
    struct chunk *next;
    void *mem;
    size_t blocks;
}chunk;
 
// 全局每个 class 的管理结构
typedef struct class_meta{
    size_t block_size;      // class 块的大小
    chunk *chunks;          // chunk 链表
    free_node *global_free; // 全局 free_list 
    pthread_mutex_t lock;   // 全局锁 保护 chunk 和 global_free
    size_t total_bytes;     // 该 class 已申请的字节大小
}class_meta;
 
static class_meta g_classes[NUM_CLASSES];
 
// 大块记录
typedef struct large_node{
    struct large_node *next;
    void *ptr;
    size_t size;
}large_node;
static large_node *g_large_list = NULL;
static pthread_mutex_t g_large_lock = PTHREAD_MUTEX_INITIALIZER;
 
// 线程局部缓存结构，每个线程保存每个 class 的小缓存栈
typedef struct tlc_bucket{
    free_node *items[THREAD_LOCAL_CACHE_LIMIT];
    int top; // 栈中的 “next”
}tlc_bucket;
 
// 每个线程的完整缓存 NUM_CLASSES 个桶
typedef struct tlc{
    tlc_bucket buckets[NUM_CLASSES];
}tlc;
 
// 使用 __thread 实现线程局部指针
static __thread tlc *thread_cache = NULL;
 
// 统计已经申请的总字节
static size_t g_total_capacity = 0;
 
// 在全局 large_list 注册大块
static void register_large(void *p, size_t n){
    if(!p) return;
    large_node *ln = malloc(sizeof(large_node));
 
    if(!ln){
        // 内存不足时直接返回，极端情况
        return;
    }
 
    ln->ptr = p;
    ln->size = n;
    // 添加节点前加锁
    pthread_mutex_lock(&g_large_lock);
    ln->next = g_large_list;
    g_large_list = ln;
    pthread_mutex_unlock(&g_large_lock);
}
 
// 释放 large_list 中的大块
static void unregister_and_free_large(void *p){
    if(!p) return;
    // 删除节点前加锁
    pthread_mutex_lock(&g_large_lock);
    large_node **pp = &g_large_list;
    while(*pp){
        if((*pp)->ptr == p){
            large_node *to = *pp;
            *pp = to->next;
            free(to->ptr);
            free(to);
            pthread_mutex_unlock(&g_large_lock);
            return;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_large_lock);
    // 没找到直接free
    free(p);
}
 
// 为当前数据分配大小合适的 class 索引
static int class_index_for_size(size_t n){
    for(int i = 0; i < (int)NUM_CLASSES; ++ i){
        // 从小到大，节省空间
        if(n <= g_classes[i].block_size) return i;
    }
    return -1;
}
 
// 为该 class 分配一个 chunk
static int class_add_chunk(int cls, size_t blocks){
    size_t bs = g_classes[cls].block_size;
    size_t bytes = blocks * bs;
    void *mem = malloc(bytes);
    if(!mem) return -1;
    chunk *c = malloc(sizeof(chunk));
    if(!c){
        free(mem);
        return -1;
    }
    c->mem = mem;
    c->blocks = blocks;
 
    // 将申请到的大块内存 chunk 分配该该class 加锁
    pthread_mutex_lock(&g_classes[cls].lock);
    c->next = g_classes[cls].chunks;
    g_classes[cls].chunks = c;
    g_classes[cls].total_bytes += bytes;
    g_total_capacity += bytes;
    // 将 chunk 划分为多个小块，并头插加入到 free_list
    for(size_t i = 0; i < blocks; ++ i){
        free_node *node = (free_node *)((char*)mem + i *bs);
        node->next = g_classes[cls].global_free;
        g_classes[cls].global_free = node;
    } 
    pthread_mutex_unlock(&g_classes[cls].lock);
}
 
// 当该线程第一次需要执行内存分配时，若该线程局部缓存尚未初始化，则进行初始化分配
static void init_thread_cache_if_need(void){
    // 若已初始化过，则返回
    if(thread_cache) return;
    thread_cache = malloc(sizeof(tlc));
    if(!thread_cache) return;
    // 初始化当前 class 缓存桶的栈顶为空
    for(int i = 0; i < (int)NUM_CLASSES; ++ i){
        thread_cache->buckets[i].top = 0;
    }
}
 
// API 实现
// 初始化内存池
int pool_init(size_t inital_bytes){
    // 初始化每个 class 的元数据
    for(int i = 0; i < (int)NUM_CLASSES; ++ i){
        g_classes[i].block_size = size_classses[i];
        g_classes[i].chunks = NULL;
        g_classes[i].global_free = NULL;
        g_classes[i].total_bytes = 0;
        pthread_mutex_init(&g_classes[i].lock, NULL); // 初始化锁
    } 
    pthread_mutex_init(&g_large_lock, NULL); // 大内存块的锁
    g_large_list = NULL;
    g_total_capacity = 0;
 
    // 计算初始内存大小
    if(inital_bytes == 0) inital_bytes = (size_t)BLOCKS_PER_CHUNK_DEFAULT * g_classes[NUM_CLASSES - 1].block_size;
    // 为每个 class 分配初始化的 chunk 小块数取决于该 class 的块大小和总内存
    size_t per_class = inital_bytes / NUM_CLASSES;
    for(int i = 0;i < (int)NUM_CLASSES; ++ i){
        size_t blocks = per_class / g_classes[i].block_size;
        if(blocks == 0) blocks = BLOCKS_PER_CHUNK_DEFAULT;
        if(class_add_chunk(i, blocks) != 0){
            fprintf(stderr, "erroe: class %d 初始chunk分配失败\n", i);
        }
    }
    return 0;
}
 
// 销毁内存池
void pool_destroy(void){
    // 释放 class 中 chunk 的内存
    for(int i = 0; i < (int)NUM_CLASSES; ++ i){
        //释放前先加锁
        pthread_mutex_lock(&g_classes[i].lock);
        chunk *c = g_classes[i].chunks;
        while(c){
            free(c->mem);
            chunk *t = c;
            c = c->next;
            free(t);
        }
        // 清空记录
        g_classes[i].chunks = NULL;
        g_classes[i].global_free = NULL;
        pthread_mutex_unlock(&g_classes[i].lock);
        pthread_mutex_destroy(&g_classes[i].lock); //锁也要销毁
    }
    // 释放 large_list ，先加锁
    pthread_mutex_lock(&g_large_lock);
    large_node *L = g_large_list;
    while(L){
        free(L->ptr);
        large_node *t = L;
        L = L->next;
        free(t);
    }
    // 清空记录
    g_large_list = NULL;
    pthread_mutex_unlock(&g_large_lock);
    pthread_mutex_destroy(&g_large_lock);
 
    // 只释放当前线程的缓存
    if(thread_cache){
        free(thread_cache);
        thread_cache = NULL;
    }
    g_total_capacity = 0;
}
 
// 使用内存池分配内存
void *pool_alloc(size_t n){
    if(n == 0) return NULL;
    init_thread_cache_if_need(); // 首次申请先初始化
 
    // idx 申请的是哪个大小的 class 的序号
    int idx = class_index_for_size(n);
    if(idx == -1){
        // 超过最大 class ，使用 malloc 并记录
        void *p = malloc(n);
        if(p) register_large(p, n);
        return p;
    }
 
    // 先检测线程内部是否有已经申请过的可用的空小块
    tlc_bucket *bucket = &thread_cache->buckets[idx];
    if(bucket->top > 0){
        // 找到之后指针下移，下次还看头指针
        bucket->top--;
        free_node *node = bucket->items[bucket->top];
        memset(node, 0, g_classes[idx].block_size);
        return (void*)node;
    }
 
    // 线程内部没有空块，检测全局自由链表中还有没有空块 加锁
    pthread_mutex_lock(&g_classes[idx].lock);
    free_node *node = g_classes[idx].global_free;
    if(node){
        g_classes[idx].global_free = node->next;
        pthread_mutex_unlock(&g_classes[idx].lock);
        memset(node, 0, g_classes[idx].block_size);
        return (void*)node;
    }
 
    // 全局自由链表中没有空块，只能新申请一个 chunk
    size_t blocks = BLOCKS_PER_CHUNK_DEFAULT;
    if(class_add_chunk(idx, blocks) != 0){  //申请失败
        pthread_mutex_unlock(&g_classes[idx].lock);
        return NULL;
    }
 
    // 从自由链表新申请到的 chunk 中取一个小块
    node = g_classes[idx].global_free;
    if(node){
        g_classes[idx].global_free = node->next;
    }
    pthread_mutex_unlock(&g_classes[idx].lock);
    if(!node) return NULL;
    memset(node, 0, g_classes[idx].block_size);
    return (void*)node; 
}
 
// 释放内存时，空小块优先放回线程内，不需要加锁，满了的话再放回全局自由链表中
void pool_free(void *p, size_t n){
    if(!p) return;
    init_thread_cache_if_need(); // 先判断当前线程是否已初始化
 
    int idx = class_index_for_size(n); // 判断是哪个字节大小的 class
    if(idx == -1){
        // 大块直接free
        unregister_and_free_large(p);
        return;
    }
 
    tlc_bucket *bucket = &thread_cache->buckets[idx];
    if(bucket->top < THREAD_LOCAL_CACHE_LIMIT){
        // 没满，栈顶上挪一格
        bucket->items[bucket->top++] = (free_node*)p;
        return;
    }
 
    // 若本地缓存已满 批量移动一部分(一半)空小块到全局 free_list 减少移动频率
    int half = THREAD_LOCAL_CACHE_LIMIT / 2;
    pthread_mutex_lock(&g_classes[idx].lock);
    for(int i = 0; i < half; ++ i){
        free_node *node = bucket->items[--bucket->top]; // 降栈顶
        node->next = g_classes[idx].global_free;
        g_classes[idx].global_free = node;
    }
    // 把最后释放的 p 也放到全局
    free_node *node_cur = (free_node*)p;
    node_cur->next = g_classes[idx].global_free;
    g_classes[idx].global_free = node_cur;
    pthread_mutex_unlock(&g_classes[idx].lock);
 
}
 
// 自定义的内存池字符串复制函数
char *pool_strdup(const char *s){
    if(!s) return NULL;
    size_t n = strlen(s) + 1;
    // 使用内存池接口
    char *p = pool_alloc(n);
    if(!p) return NULL;
    memcpy(p, s, n);
    return p;
}
 
// 返回最大 class 的 block 大小
size_t pool_block_size(void) {
    return g_classes[NUM_CLASSES-1].block_size;
}
 
//返回内存池当前管理的总内存容量
size_t pool_capacity(void) {
    return g_total_capacity;
}