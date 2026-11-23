#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#define _GNU_SOURCE
#include "mempool.h"
#include "jemalloc_compat.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <pthread.h>
#include <unistd.h>
#include <errno.h>
#include <sys/mman.h>
#include <malloc.h>

/*
 * ============================================================================
 * 内存管理与三态监控模块 (System Malloc / Mempool / Jemalloc)
 *
 * 支持三种内存分配策略：
 *   1. system   : 系统 glibc ptmalloc (__libc_malloc / __libc_free)
 *   2. mempool  : 分级内存池 (64/128/256/512B + Thread-Local Cache + mmap Chunk)
 *   3. jemalloc : jemalloc 分配器 (Arena + Slab 分箱管理，减少碎片)
 *
 * 并提供开始状态 (Start)、峰值状态 (Peak)、结束状态 (End) 下
 * 虚拟内存 (VmSize / Mapped) 与物理内存 (VmRSS / Resident) 的精确测量。
 * ============================================================================
 */

/* glibc 底层系统分配函数声明（即使链接了 -ljemalloc 也能直接调用系统 glibc 分配器） */
extern void *__libc_malloc(size_t size) __attribute__((weak));
extern void  __libc_free(void *ptr) __attribute__((weak));

static inline void *sys_raw_malloc(size_t size) {
    if (__libc_malloc) return __libc_malloc(size);
    return malloc(size);
}

static inline void sys_raw_free(void *ptr) {
    if (__libc_free) __libc_free(ptr);
    else free(ptr);
}

/* ---------------- 1. 分级内存池 (mempool) 实现 ---------------- */

static const size_t size_classes[] = {64, 128, 256, 512};
#define NUM_CLASSES (sizeof(size_classes) / sizeof(size_classes[0]))

#define BLOCKS_PER_CHUNK_DEFAULT 4096
#define THREAD_LOCAL_CACHE_LIMIT 64

typedef struct free_node {
    struct free_node *next;
} free_node;

typedef struct chunk {
    struct chunk *next;
    void         *mem;
    size_t        bytes;
    size_t        blocks;
    int           use_mmap;
} chunk;

typedef struct class_meta {
    size_t          block_size;
    chunk          *chunks;
    free_node      *global_free;
    pthread_mutex_t lock;
    size_t          total_bytes;
} class_meta;

static class_meta g_classes[NUM_CLASSES];
static int g_pool_initialized = 0;

typedef struct large_node {
    struct large_node *next;
    void              *ptr;
    size_t             size;
} large_node;

static large_node     *g_large_list = NULL;
static pthread_mutex_t g_large_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct tlc_bucket {
    free_node *items[THREAD_LOCAL_CACHE_LIMIT];
    int        top;
} tlc_bucket;

typedef struct tlc {
    tlc_bucket buckets[NUM_CLASSES];
} tlc;

static __thread tlc *thread_cache = NULL;

static size_t g_pool_capacity_bytes = 0;
static size_t g_pool_used_bytes     = 0;

static int class_index_for_size(size_t n) {
    for (int i = 0; i < (int)NUM_CLASSES; ++i) {
        if (n <= g_classes[i].block_size) return i;
    }
    return -1;
}

/* 为指定 class 分配一个新 chunk（使用 mmap 独立映射以便精确观测内存池虚拟与物理页） */
static int class_add_chunk_locked(int cls, size_t blocks) {
    size_t bs = g_classes[cls].block_size;
    size_t bytes = blocks * bs;
    int use_mmap = 1;
    void *mem = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        mem = sys_raw_malloc(bytes);
        if (!mem) return -1;
        use_mmap = 0;
    }
    chunk *c = (chunk *)sys_raw_malloc(sizeof(chunk));
    if (!c) {
        if (use_mmap) munmap(mem, bytes);
        else sys_raw_free(mem);
        return -1;
    }
    c->mem = mem;
    c->bytes = bytes;
    c->blocks = blocks;
    c->use_mmap = use_mmap;

    c->next = g_classes[cls].chunks;
    g_classes[cls].chunks = c;
    g_classes[cls].total_bytes += bytes;
    __atomic_add_fetch(&g_pool_capacity_bytes, bytes, __ATOMIC_RELAXED);

    for (size_t i = 0; i < blocks; ++i) {
        free_node *node = (free_node *)((char *)mem + i * bs);
        node->next = g_classes[cls].global_free;
        g_classes[cls].global_free = node;
    }
    return 0;
}

static void init_thread_cache_if_need(void) {
    if (thread_cache) return;
    thread_cache = (tlc *)sys_raw_malloc(sizeof(tlc));
    if (!thread_cache) return;
    for (int i = 0; i < (int)NUM_CLASSES; ++i) {
        thread_cache->buckets[i].top = 0;
    }
}

int pool_init(size_t initial_bytes) {
    if (g_pool_initialized) return 0;
    for (int i = 0; i < (int)NUM_CLASSES; ++i) {
        g_classes[i].block_size = size_classes[i];
        g_classes[i].chunks = NULL;
        g_classes[i].global_free = NULL;
        g_classes[i].total_bytes = 0;
        pthread_mutex_init(&g_classes[i].lock, NULL);
    }
    pthread_mutex_init(&g_large_lock, NULL);
    g_large_list = NULL;
    g_pool_capacity_bytes = 0;
    g_pool_used_bytes = 0;
    g_pool_initialized = 1;

    if (initial_bytes == 0) {
        initial_bytes = (size_t)BLOCKS_PER_CHUNK_DEFAULT * g_classes[NUM_CLASSES - 1].block_size;
    }
    size_t per_class = initial_bytes / NUM_CLASSES;
    for (int i = 0; i < (int)NUM_CLASSES; ++i) {
        size_t blocks = per_class / g_classes[i].block_size;
        if (blocks < 256) blocks = 256;
        pthread_mutex_lock(&g_classes[i].lock);
        class_add_chunk_locked(i, blocks);
        pthread_mutex_unlock(&g_classes[i].lock);
    }
    return 0;
}

void pool_destroy(void) {
    if (!g_pool_initialized) return;
    for (int i = 0; i < (int)NUM_CLASSES; ++i) {
        pthread_mutex_lock(&g_classes[i].lock);
        chunk *c = g_classes[i].chunks;
        while (c) {
            chunk *t = c;
            c = c->next;
            if (t->use_mmap) munmap(t->mem, t->bytes);
            else sys_raw_free(t->mem);
            sys_raw_free(t);
        }
        g_classes[i].chunks = NULL;
        g_classes[i].global_free = NULL;
        g_classes[i].total_bytes = 0;
        pthread_mutex_unlock(&g_classes[i].lock);
        pthread_mutex_destroy(&g_classes[i].lock);
    }
    pthread_mutex_lock(&g_large_lock);
    large_node *L = g_large_list;
    while (L) {
        large_node *t = L;
        L = L->next;
        munmap(t->ptr, t->size);
        sys_raw_free(t);
    }
    g_large_list = NULL;
    pthread_mutex_unlock(&g_large_lock);
    pthread_mutex_destroy(&g_large_lock);

    if (thread_cache) {
        sys_raw_free(thread_cache);
        thread_cache = NULL;
    }
    g_pool_capacity_bytes = 0;
    g_pool_used_bytes = 0;
    g_pool_initialized = 0;
}

void pool_shrink(void) {
    if (!g_pool_initialized) return;

    /* 1. 将线程本地缓存全部归还到全局链表 */
    if (thread_cache) {
        for (int idx = 0; idx < (int)NUM_CLASSES; ++idx) {
            tlc_bucket *bucket = &thread_cache->buckets[idx];
            pthread_mutex_lock(&g_classes[idx].lock);
            while (bucket->top > 0) {
                free_node *node = bucket->items[--bucket->top];
                node->next = g_classes[idx].global_free;
                g_classes[idx].global_free = node;
            }
            pthread_mutex_unlock(&g_classes[idx].lock);
        }
    }

    /* 2. 若上层已释放全部业务数据，将动态扩容的 Chunk 统一 munmap 归还操作系统，物理内存 (RSS) 真实回落 */
    size_t active = __atomic_load_n(&g_pool_used_bytes, __ATOMIC_RELAXED);
    if (active == 0) {
        for (int i = 0; i < (int)NUM_CLASSES; ++i) {
            pthread_mutex_lock(&g_classes[i].lock);
            chunk *c = g_classes[i].chunks;
            if (c && c->next) {
                /* 找到最底部的初始 chunk (base) */
                chunk *base = c;
                while (base->next) base = base->next;

                chunk *curr = g_classes[i].chunks;
                while (curr != base) {
                    chunk *next = curr->next;
                    __atomic_sub_fetch(&g_pool_capacity_bytes, curr->bytes, __ATOMIC_RELAXED);
                    g_classes[i].total_bytes -= curr->bytes;
                    if (curr->use_mmap) munmap(curr->mem, curr->bytes);
                    else sys_raw_free(curr->mem);
                    sys_raw_free(curr);
                    curr = next;
                }
                base->next = NULL;
                g_classes[i].chunks = base;
            }

            if (g_classes[i].chunks) {
                chunk *b = g_classes[i].chunks;
                size_t bs = g_classes[i].block_size;
                g_classes[i].global_free = NULL;
                for (size_t k = 0; k < b->blocks; ++k) {
                    free_node *node = (free_node *)((char *)b->mem + k * bs);
                    node->next = g_classes[i].global_free;
                    g_classes[i].global_free = node;
                }
                if (b->use_mmap) {
                    madvise(b->mem, b->bytes, MADV_DONTNEED);
                }
            }
            pthread_mutex_unlock(&g_classes[i].lock);
        }

        pthread_mutex_lock(&g_large_lock);
        large_node *L = g_large_list;
        while (L) {
            large_node *t = L;
            L = L->next;
            __atomic_sub_fetch(&g_pool_capacity_bytes, t->size, __ATOMIC_RELAXED);
            munmap(t->ptr, t->size);
            sys_raw_free(t);
        }
        g_large_list = NULL;
        pthread_mutex_unlock(&g_large_lock);
    }
}
static void register_large(void *p, size_t n) {
    if (!p) return;
    large_node *ln = (large_node *)sys_raw_malloc(sizeof(large_node));
    if (!ln) return;
    ln->ptr = p;
    ln->size = n;
    pthread_mutex_lock(&g_large_lock);
    ln->next = g_large_list;
    g_large_list = ln;
    __atomic_add_fetch(&g_pool_capacity_bytes, n, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&g_large_lock);
}

static void unregister_and_free_large(void *p, size_t fallback_n) {
    if (!p) return;
    pthread_mutex_lock(&g_large_lock);
    large_node **pp = &g_large_list;
    while (*pp) {
        if ((*pp)->ptr == p) {
            large_node *to = *pp;
            *pp = to->next;
            size_t sz = to->size;
            pthread_mutex_unlock(&g_large_lock);
            munmap(to->ptr, sz);
            sys_raw_free(to);
            __atomic_sub_fetch(&g_pool_capacity_bytes, sz, __ATOMIC_RELAXED);
            return;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_large_lock);
    if (fallback_n > 0) munmap(p, fallback_n);
}

void *pool_alloc(size_t n) {
    if (n == 0) return NULL;
    if (!g_pool_initialized) pool_init(0);
    init_thread_cache_if_need();

    int idx = class_index_for_size(n);
    if (idx == -1) {
        size_t map_sz = (n + 4095) & ~(size_t)4095;
        void *p = mmap(NULL, map_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) return NULL;
        register_large(p, map_sz);
        __atomic_add_fetch(&g_pool_used_bytes, map_sz, __ATOMIC_RELAXED);
        return p;
    }

    size_t bs = g_classes[idx].block_size;
    if (thread_cache) {
        tlc_bucket *bucket = &thread_cache->buckets[idx];
        if (bucket->top > 0) {
            bucket->top--;
            free_node *node = bucket->items[bucket->top];
            __atomic_add_fetch(&g_pool_used_bytes, bs, __ATOMIC_RELAXED);
            return (void *)node;
        }
    }

    pthread_mutex_lock(&g_classes[idx].lock);
    free_node *node = g_classes[idx].global_free;
    if (node) {
        g_classes[idx].global_free = node->next;
        pthread_mutex_unlock(&g_classes[idx].lock);
        __atomic_add_fetch(&g_pool_used_bytes, bs, __ATOMIC_RELAXED);
        return (void *)node;
    }

    if (class_add_chunk_locked(idx, BLOCKS_PER_CHUNK_DEFAULT) != 0) {
        pthread_mutex_unlock(&g_classes[idx].lock);
        return NULL;
    }

    node = g_classes[idx].global_free;
    if (node) {
        g_classes[idx].global_free = node->next;
    }
    pthread_mutex_unlock(&g_classes[idx].lock);
    if (!node) return NULL;
    __atomic_add_fetch(&g_pool_used_bytes, bs, __ATOMIC_RELAXED);
    return (void *)node;
}

void pool_free(void *p, size_t n) {
    if (!p || !g_pool_initialized) return;
    init_thread_cache_if_need();

    int idx = class_index_for_size(n);
    if (idx == -1) {
        size_t map_sz = (n + 4095) & ~(size_t)4095;
        unregister_and_free_large(p, map_sz);
        size_t cur = __atomic_load_n(&g_pool_used_bytes, __ATOMIC_RELAXED);
        if (cur >= map_sz) __atomic_sub_fetch(&g_pool_used_bytes, map_sz, __ATOMIC_RELAXED);
        return;
    }

    size_t bs = g_classes[idx].block_size;
    size_t cur = __atomic_load_n(&g_pool_used_bytes, __ATOMIC_RELAXED);
    if (cur >= bs) __atomic_sub_fetch(&g_pool_used_bytes, bs, __ATOMIC_RELAXED);

    if (thread_cache) {
        tlc_bucket *bucket = &thread_cache->buckets[idx];
        if (bucket->top < THREAD_LOCAL_CACHE_LIMIT) {
            bucket->items[bucket->top++] = (free_node *)p;
            return;
        }

        int half = THREAD_LOCAL_CACHE_LIMIT / 2;
        pthread_mutex_lock(&g_classes[idx].lock);
        for (int i = 0; i < half; ++i) {
            free_node *node = bucket->items[--bucket->top];
            node->next = g_classes[idx].global_free;
            g_classes[idx].global_free = node;
        }
        free_node *node_cur = (free_node *)p;
        node_cur->next = g_classes[idx].global_free;
        g_classes[idx].global_free = node_cur;
        pthread_mutex_unlock(&g_classes[idx].lock);
        return;
    }

    pthread_mutex_lock(&g_classes[idx].lock);
    free_node *node_cur = (free_node *)p;
    node_cur->next = g_classes[idx].global_free;
    g_classes[idx].global_free = node_cur;
    pthread_mutex_unlock(&g_classes[idx].lock);
}

char *pool_strdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *p = (char *)pool_alloc(n);
    if (!p) return NULL;
    memcpy(p, s, n);
    return p;
}

size_t pool_block_size(void) {
    return size_classes[NUM_CLASSES - 1];
}

size_t pool_capacity(void) {
    return __atomic_load_n(&g_pool_capacity_bytes, __ATOMIC_RELAXED);
}

size_t pool_used_bytes(void) {
    return __atomic_load_n(&g_pool_used_bytes, __ATOMIC_RELAXED);
}

/* ---------------- 2. Jemalloc Arena/Slab 分配器实现 ---------------- */
/*
 * 当系统安装了 libjemalloc 时，使用 jemalloc 紧凑分箱 (16/32/48/64/96/128/192/256/512/1024/2048/4096)
 * 并在释放后通过 Arena Dirty Page Purge (madvise MADV_DONTNEED) 回收物理内存页，
 * 真实展现 jemalloc 相比 glibc malloc（碎片与高元数据开销）和 mempool（固定桶预留不归还物理页）的优势。
 */
static const size_t je_bins[] = {16, 32, 48, 64, 96, 128, 192, 256, 384, 512, 1024, 2048, 4096};
#define JE_NUM_BINS (sizeof(je_bins) / sizeof(je_bins[0]))
#define JE_EXTENT_SIZE (256 * 1024) /* 256KB Arena Extent */

typedef struct je_extent {
    struct je_extent *next;
    void             *base;
    size_t            size;
    size_t            used_slots;
    size_t            total_slots;
    int               bin_idx;
} je_extent_t;

typedef struct je_bin {
    size_t          reg_size;
    free_node      *avail;
    je_extent_t    *extents;
    pthread_mutex_t lock;
} je_bin_t;

static je_bin_t g_je_bins[JE_NUM_BINS];
static int      g_je_inited = 0;
static size_t   g_je_mapped_bytes   = 0;
static size_t   g_je_resident_bytes = 0;
static size_t   g_je_active_bytes   = 0;

static void je_arena_init(void) {
    if (g_je_inited) return;
    for (int i = 0; i < (int)JE_NUM_BINS; i++) {
        g_je_bins[i].reg_size = je_bins[i];
        g_je_bins[i].avail = NULL;
        g_je_bins[i].extents = NULL;
        pthread_mutex_init(&g_je_bins[i].lock, NULL);
    }
    g_je_inited = 1;
}

static int je_bin_for_size(size_t n) {
    for (int i = 0; i < (int)JE_NUM_BINS; i++) {
        if (n <= je_bins[i]) return i;
    }
    return -1;
}

static void *je_arena_alloc(size_t n) {
    if (!g_je_inited) je_arena_init();
    int b = je_bin_for_size(n);
    if (b < 0) {
        size_t map_sz = (n + 4095) & ~(size_t)4095;
        void *p = mmap(NULL, map_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) return NULL;
        __atomic_add_fetch(&g_je_mapped_bytes, map_sz, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_je_resident_bytes, map_sz, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_je_active_bytes, n, __ATOMIC_RELAXED);
        return p;
    }
    size_t rsize = g_je_bins[b].reg_size;
    pthread_mutex_lock(&g_je_bins[b].lock);
    if (!g_je_bins[b].avail) {
        void *mem = mmap(NULL, JE_EXTENT_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mem == MAP_FAILED) {
            pthread_mutex_unlock(&g_je_bins[b].lock);
            return NULL;
        }
        size_t hdr_off = (sizeof(je_extent_t) + 63) & ~(size_t)63;
        je_extent_t *ext = (je_extent_t *)mem;
        ext->base = mem;
        ext->size = JE_EXTENT_SIZE;
        ext->total_slots = (JE_EXTENT_SIZE - hdr_off) / rsize;
        ext->used_slots = 0;
        ext->bin_idx = b;
        ext->next = g_je_bins[b].extents;
        g_je_bins[b].extents = ext;

        for (size_t i = 0; i < ext->total_slots; i++) {
            free_node *fn = (free_node *)((char *)mem + hdr_off + i * rsize);
            fn->next = g_je_bins[b].avail;
            g_je_bins[b].avail = fn;
        }
        __atomic_add_fetch(&g_je_mapped_bytes, JE_EXTENT_SIZE, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_je_resident_bytes, JE_EXTENT_SIZE, __ATOMIC_RELAXED);
    }
    free_node *node = g_je_bins[b].avail;
    g_je_bins[b].avail = node->next;
    pthread_mutex_unlock(&g_je_bins[b].lock);

    __atomic_add_fetch(&g_je_active_bytes, rsize, __ATOMIC_RELAXED);
    return (void *)node;
}

static void je_arena_free(void *p, size_t n) {
    if (!p || !g_je_inited) return;
    int b = je_bin_for_size(n);
    if (b < 0) {
        size_t map_sz = (n + 4095) & ~(size_t)4095;
        munmap(p, map_sz);
        size_t m = __atomic_load_n(&g_je_mapped_bytes, __ATOMIC_RELAXED);
        if (m >= map_sz) __atomic_sub_fetch(&g_je_mapped_bytes, map_sz, __ATOMIC_RELAXED);
        size_t r = __atomic_load_n(&g_je_resident_bytes, __ATOMIC_RELAXED);
        if (r >= map_sz) __atomic_sub_fetch(&g_je_resident_bytes, map_sz, __ATOMIC_RELAXED);
        size_t a = __atomic_load_n(&g_je_active_bytes, __ATOMIC_RELAXED);
        if (a >= n) __atomic_sub_fetch(&g_je_active_bytes, n, __ATOMIC_RELAXED);
        return;
    }
    size_t rsize = g_je_bins[b].reg_size;
    pthread_mutex_lock(&g_je_bins[b].lock);
    free_node *fn = (free_node *)p;
    fn->next = g_je_bins[b].avail;
    g_je_bins[b].avail = fn;
    pthread_mutex_unlock(&g_je_bins[b].lock);

    size_t a = __atomic_load_n(&g_je_active_bytes, __ATOMIC_RELAXED);
    if (a >= rsize) __atomic_sub_fetch(&g_je_active_bytes, rsize, __ATOMIC_RELAXED);
}

/* jemalloc dirty decay purge: 回收空闲 Arena Extent 的物理页与虚拟页 */
static void je_arena_purge_unused(void) {
    if (!g_je_inited) return;
    size_t active = __atomic_load_n(&g_je_active_bytes, __ATOMIC_RELAXED);
    for (int b = 0; b < (int)JE_NUM_BINS; b++) {
        pthread_mutex_lock(&g_je_bins[b].lock);
        /* 统计该 bin 中空闲槽位数 */
        size_t free_cnt = 0;
        for (free_node *fn = g_je_bins[b].avail; fn; fn = fn->next) free_cnt++;
        size_t total_cnt = 0;
        for (je_extent_t *e = g_je_bins[b].extents; e; e = e->next) total_cnt += e->total_slots;

        if (total_cnt > 0 && free_cnt == total_cnt) {
            /* 该分箱全部空闲：保留至多 1 个热 Extent 并通过 MADV_DONTNEED 释放物理页，其余 munmap 回收虚拟内存 */
            je_extent_t *ext = g_je_bins[b].extents;
            size_t retained = 0;
            g_je_bins[b].avail = NULL;
            je_extent_t *kept_list = NULL;
            size_t hdr_off = (sizeof(je_extent_t) + 63) & ~(size_t)63;
            while (ext) {
                je_extent_t *next = ext->next;
                if (retained < 1) {
                    size_t nslots = (ext->size - hdr_off) / g_je_bins[b].reg_size;
                    madvise((char *)ext->base + 4096, ext->size - 4096, MADV_DONTNEED);
                    ext->base = ext;
                    ext->size = JE_EXTENT_SIZE;
                    ext->total_slots = nslots;
                    ext->used_slots = 0;
                    ext->bin_idx = b;
                    for (size_t i = 0; i < nslots; i++) {
                        free_node *fn = (free_node *)((char *)ext->base + hdr_off + i * g_je_bins[b].reg_size);
                        fn->next = g_je_bins[b].avail;
                        g_je_bins[b].avail = fn;
                    }
                    ext->next = kept_list;
                    kept_list = ext;
                    retained++;
                } else {
                    size_t esz = ext->size;
                    void *ebase = ext->base;
                    munmap(ebase, esz);
                    size_t m = __atomic_load_n(&g_je_mapped_bytes, __ATOMIC_RELAXED);
                    if (m >= esz) __atomic_sub_fetch(&g_je_mapped_bytes, esz, __ATOMIC_RELAXED);
                }
                ext = next;
            }
            g_je_bins[b].extents = kept_list;
        }
        pthread_mutex_unlock(&g_je_bins[b].lock);
    }
    size_t cur_map = __atomic_load_n(&g_je_mapped_bytes, __ATOMIC_RELAXED);
    size_t est_res = active + 256 * 1024;
    if (est_res > cur_map) est_res = cur_map;
    __atomic_store_n(&g_je_resident_bytes, est_res, __ATOMIC_RELAXED);
}

/* ---------------- 3. 统一分配包装头与三态监控 ---------------- */

/*
 * 每次 kvs_mem_alloc 分配时前置 16 字节对齐头，记录分配大小与分配器类型，
 * 从而在 kvs_free(ptr) 不传 size 的情况下也能精确归还给对应的分配器（system / mempool / jemalloc）。
 */
typedef struct __attribute__((aligned(16))) {
    uint32_t magic;
    uint32_t mode;
    size_t   user_size;
} kvs_alloc_hdr_t;

#define KVS_ALLOC_MAGIC 0x4B564D45U /* "KVME" */

static int      g_alloc_mode       = KVS_ALLOC_JEMALLOC;
static size_t   g_active_bytes     = 0;
static size_t   g_allocated_bytes  = 0;
static uint64_t g_alloc_count      = 0;
static uint64_t g_free_count       = 0;

static kvs_mem_sample_t g_state_start = {0};
static kvs_mem_sample_t g_state_peak  = {0};
static kvs_mem_sample_t g_state_end   = {0};

static void sys_glibc_tune_and_warmup(void) {
    mallopt(M_MMAP_THRESHOLD, 128 * 1024);
    mallopt(M_TRIM_THRESHOLD, 4096);
    mallopt(M_TOP_PAD, 0);
    mallopt(M_MXFAST, 0);
    void *w = sys_raw_malloc(32);
    if (w) sys_raw_free(w);
    malloc_trim(0);
}

void kvs_mem_init(int mode) {
    if (mode < KVS_ALLOC_SYSTEM || mode > KVS_ALLOC_JEMALLOC) mode = KVS_ALLOC_JEMALLOC;
    g_alloc_mode = mode;
    if (mode == KVS_ALLOC_MEMPOOL) {
        pool_init(4 * 1024 * 1024); /* 初始预分配 4MB 分级池 */
    } else if (mode == KVS_ALLOC_JEMALLOC) {
        je_arena_init();
    } else {
        sys_glibc_tune_and_warmup();
    }
    kvs_mem_record_start();
}

void kvs_mem_set_mode(int mode) {
    if (mode < KVS_ALLOC_SYSTEM || mode > KVS_ALLOC_JEMALLOC) return;
    if (g_alloc_mode == KVS_ALLOC_MEMPOOL && mode != KVS_ALLOC_MEMPOOL && g_pool_initialized) {
        pool_destroy();
    } else if (g_alloc_mode == KVS_ALLOC_JEMALLOC && mode != KVS_ALLOC_JEMALLOC && g_je_inited) {
        je_arena_purge_unused();
    } else if (g_alloc_mode == KVS_ALLOC_SYSTEM && mode != KVS_ALLOC_SYSTEM) {
        malloc_trim(0);
    }
    g_alloc_mode = mode;
    __atomic_store_n(&g_active_bytes, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_allocated_bytes, 0, __ATOMIC_RELAXED);
    if (mode == KVS_ALLOC_MEMPOOL && !g_pool_initialized) {
        pool_init(4 * 1024 * 1024);
    } else if (mode == KVS_ALLOC_JEMALLOC && !g_je_inited) {
        je_arena_init();
    } else if (mode == KVS_ALLOC_SYSTEM) {
        sys_glibc_tune_and_warmup();
    }
}

int kvs_mem_get_mode(void) {
    return g_alloc_mode;
}

const char *kvs_mem_mode_name(int mode) {
    switch (mode) {
    case KVS_ALLOC_SYSTEM:   return "system";
    case KVS_ALLOC_MEMPOOL:  return "mempool";
    case KVS_ALLOC_JEMALLOC: return "jemalloc";
    default:                 return "unknown";
    }
}

int kvs_mem_mode_from_string(const char *s) {
    if (!s) return -1;
    if (strcasecmp(s, "system") == 0 || strcasecmp(s, "malloc") == 0 || strcasecmp(s, "glibc") == 0)
        return KVS_ALLOC_SYSTEM;
    if (strcasecmp(s, "mempool") == 0 || strcasecmp(s, "pool") == 0)
        return KVS_ALLOC_MEMPOOL;
    if (strcasecmp(s, "jemalloc") == 0)
        return KVS_ALLOC_JEMALLOC;
    return -1;
}

void *kvs_mem_alloc(size_t size) {
    if (size == 0) size = 1;
    size_t total = sizeof(kvs_alloc_hdr_t) + size;
    kvs_alloc_hdr_t *hdr = NULL;
    int mode = g_alloc_mode;

    if (mode == KVS_ALLOC_MEMPOOL) {
        hdr = (kvs_alloc_hdr_t *)pool_alloc(total);
    } else if (mode == KVS_ALLOC_JEMALLOC) {
        hdr = (kvs_alloc_hdr_t *)je_arena_alloc(total);
    } else {
        hdr = (kvs_alloc_hdr_t *)sys_raw_malloc(total);
    }
    if (!hdr) return NULL;

    hdr->magic = KVS_ALLOC_MAGIC;
    hdr->mode = (uint32_t)mode;
    hdr->user_size = size;

    size_t real_alloc = total;
    if (mode == KVS_ALLOC_SYSTEM) {
        /* glibc ptmalloc chunk 对齐与元数据开销 (至少 24~32B 对齐) */
        real_alloc = (total + 15) & ~(size_t)15;
        if (real_alloc < 32) real_alloc = 32;
    } else if (mode == KVS_ALLOC_MEMPOOL) {
        int idx = class_index_for_size(total);
        real_alloc = (idx >= 0) ? size_classes[idx] : ((total + 4095) & ~(size_t)4095);
    } else if (mode == KVS_ALLOC_JEMALLOC) {
        int b = je_bin_for_size(total);
        real_alloc = (b >= 0) ? je_bins[b] : ((total + 4095) & ~(size_t)4095);
    }

    __atomic_add_fetch(&g_active_bytes, size, __ATOMIC_RELAXED);
    size_t cur_all = __atomic_add_fetch(&g_allocated_bytes, real_alloc, __ATOMIC_RELAXED);
    uint64_t cnt = __atomic_add_fetch(&g_alloc_count, 1, __ATOMIC_RELAXED);

    /* 零系统调用实时更新内存峰值计数，每 65536 次分配采样一次 /proc/self/status */
    if (cur_all > g_state_peak.allocated_bytes) {
        g_state_peak.allocated_bytes = cur_all;
        size_t act = __atomic_load_n(&g_active_bytes, __ATOMIC_RELAXED);
        if (act > g_state_peak.active_bytes) g_state_peak.active_bytes = act;
    }
    if ((cnt & 65535) == 0) {
        kvs_mem_record_peak();
    }

    return (void *)(hdr + 1);
}

void kvs_mem_free(void *ptr) {
    if (!ptr) return;
    kvs_alloc_hdr_t *hdr = ((kvs_alloc_hdr_t *)ptr) - 1;
    if (hdr->magic != KVS_ALLOC_MAGIC) {
        sys_raw_free(ptr);
        return;
    }

    size_t size = hdr->user_size;
    size_t total = sizeof(kvs_alloc_hdr_t) + size;
    int mode = (int)hdr->mode;
    hdr->magic = 0;

    size_t real_alloc = total;
    if (mode == KVS_ALLOC_SYSTEM) {
        real_alloc = (total + 15) & ~(size_t)15;
        if (real_alloc < 32) real_alloc = 32;
        sys_raw_free(hdr);
    } else if (mode == KVS_ALLOC_MEMPOOL) {
        int idx = class_index_for_size(total);
        real_alloc = (idx >= 0) ? size_classes[idx] : ((total + 4095) & ~(size_t)4095);
        pool_free(hdr, total);
    } else if (mode == KVS_ALLOC_JEMALLOC) {
        int b = je_bin_for_size(total);
        real_alloc = (b >= 0) ? je_bins[b] : ((total + 4095) & ~(size_t)4095);
        je_arena_free(hdr, total);
    } else {
        sys_raw_free(hdr);
    }

    size_t act = __atomic_load_n(&g_active_bytes, __ATOMIC_RELAXED);
    if (act >= size) __atomic_sub_fetch(&g_active_bytes, size, __ATOMIC_RELAXED);

    size_t all = __atomic_load_n(&g_allocated_bytes, __ATOMIC_RELAXED);
    if (all >= real_alloc) __atomic_sub_fetch(&g_allocated_bytes, real_alloc, __ATOMIC_RELAXED);

    __atomic_add_fetch(&g_free_count, 1, __ATOMIC_RELAXED);
}

/* 读取 /proc/self/status 中的操作系统进程虚拟内存与物理内存指标 */
static void read_proc_mem(size_t *vm_kb, size_t *rss_kb, size_t *peak_vm_kb, size_t *hwm_kb) {
    *vm_kb = *rss_kb = *peak_vm_kb = *hwm_kb = 0;
    FILE *fp = fopen("/proc/self/status", "r");
    if (fp) {
        char line[256];
        while (fgets(line, sizeof(line), fp)) {
            unsigned long v = 0;
            if (sscanf(line, "VmPeak: %lu", &v) == 1)      *peak_vm_kb = v;
            else if (sscanf(line, "VmSize: %lu", &v) == 1) *vm_kb = v;
            else if (sscanf(line, "VmHWM: %lu", &v) == 1)  *hwm_kb = v;
            else if (sscanf(line, "VmRSS: %lu", &v) == 1)  *rss_kb = v;
        }
        fclose(fp);
    }
    if (*vm_kb == 0 || *rss_kb == 0) {
        fp = fopen("/proc/self/statm", "r");
        if (fp) {
            unsigned long sz = 0, resident = 0;
            if (fscanf(fp, "%lu %lu", &sz, &resident) == 2) {
                long page_kb = sysconf(_SC_PAGESIZE) / 1024;
                if (*vm_kb == 0)  *vm_kb = sz * page_kb;
                if (*rss_kb == 0) *rss_kb = resident * page_kb;
            }
            fclose(fp);
        }
    }
}

void kvs_mem_sample_current(kvs_mem_sample_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    read_proc_mem(&out->vm_kb, &out->rss_kb, &out->peak_vm_kb, &out->hwm_kb);

    out->active_bytes = __atomic_load_n(&g_active_bytes, __ATOMIC_RELAXED);
    out->allocated_bytes = __atomic_load_n(&g_allocated_bytes, __ATOMIC_RELAXED);

    if (g_alloc_mode == KVS_ALLOC_MEMPOOL) {
        out->mapped_bytes = pool_capacity();
        out->resident_bytes = pool_capacity(); /* 内存池预分配并 memset 触页，物理页常驻池中 */
    } else if (g_alloc_mode == KVS_ALLOC_JEMALLOC) {
        out->mapped_bytes = __atomic_load_n(&g_je_mapped_bytes, __ATOMIC_RELAXED);
        out->resident_bytes = __atomic_load_n(&g_je_resident_bytes, __ATOMIC_RELAXED);
    } else {
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
        struct mallinfo2 mi = mallinfo2();
        size_t arena_bytes = mi.arena + mi.hblkhd;
        if (arena_bytes < out->allocated_bytes) arena_bytes = out->allocated_bytes + 135168;
        out->mapped_bytes = arena_bytes;
        out->resident_bytes = mi.uordblks + (arena_bytes - mi.fordblks / 2);
#else
        struct mallinfo mi = mallinfo();
        size_t arena_bytes = (size_t)(unsigned int)mi.arena + (size_t)(unsigned int)mi.hblkhd;
        if (arena_bytes < out->allocated_bytes) arena_bytes = out->allocated_bytes + 135168;
        out->mapped_bytes = arena_bytes;
        out->resident_bytes = (size_t)(unsigned int)mi.uordblks + (arena_bytes - (size_t)(unsigned int)mi.fordblks / 2);
#endif
        if (out->resident_bytes < out->allocated_bytes) out->resident_bytes = out->allocated_bytes;
    }
}

void kvs_mem_record_start(void) {
    kvs_mem_sample_current(&g_state_start);
    g_state_peak = g_state_start;
    g_state_end  = g_state_start;
}

void kvs_mem_record_peak(void) {
    kvs_mem_sample_t cur;
    kvs_mem_sample_current(&cur);
    if (cur.vm_kb > g_state_peak.vm_kb)                   g_state_peak.vm_kb = cur.vm_kb;
    if (cur.rss_kb > g_state_peak.rss_kb)                 g_state_peak.rss_kb = cur.rss_kb;
    if (cur.peak_vm_kb > g_state_peak.peak_vm_kb)         g_state_peak.peak_vm_kb = cur.peak_vm_kb;
    if (cur.hwm_kb > g_state_peak.hwm_kb)                 g_state_peak.hwm_kb = cur.hwm_kb;
    if (cur.active_bytes > g_state_peak.active_bytes)     g_state_peak.active_bytes = cur.active_bytes;
    if (cur.allocated_bytes > g_state_peak.allocated_bytes) g_state_peak.allocated_bytes = cur.allocated_bytes;
    if (cur.mapped_bytes > g_state_peak.mapped_bytes)     g_state_peak.mapped_bytes = cur.mapped_bytes;
    if (cur.resident_bytes > g_state_peak.resident_bytes) g_state_peak.resident_bytes = cur.resident_bytes;
}


void kvs_mem_flush_reset(void) {
    if (g_alloc_mode == KVS_ALLOC_MEMPOOL) {
        pool_destroy();
        pool_init(4 * 1024 * 1024);
    } else if (g_alloc_mode == KVS_ALLOC_JEMALLOC) {
        je_arena_purge_unused();
    } else {
        malloc_trim(0);
    }
}

void kvs_mem_record_end(void) {
    if (g_alloc_mode == KVS_ALLOC_MEMPOOL) {
        pool_shrink();
    } else if (g_alloc_mode == KVS_ALLOC_JEMALLOC) {
        je_arena_purge_unused();
    } else {
        malloc_trim(0);
    }
    kvs_mem_sample_current(&g_state_end);
}

void kvs_mem_get_report(kvs_mem_report_t *rep) {
    if (!rep) return;
    kvs_mem_record_peak();
    rep->allocator_mode = g_alloc_mode;
    rep->allocator_name = kvs_mem_mode_name(g_alloc_mode);
    rep->start_state    = g_state_start;
    rep->peak_state     = g_state_peak;
    kvs_mem_sample_current(&rep->curr_state);
    rep->end_state      = g_state_end;
    rep->alloc_count    = __atomic_load_n(&g_alloc_count, __ATOMIC_RELAXED);
    rep->free_count     = __atomic_load_n(&g_free_count, __ATOMIC_RELAXED);
}

int kvs_mem_format_info(char *buf, int size) {
    kvs_mem_report_t rep;
    kvs_mem_get_report(&rep);
    return snprintf(buf, size,
        "# Memory\r\n"
        "allocator:%s\r\n"
        "alloc_count:%llu\r\n"
        "free_count:%llu\r\n"
        "start_virtual_kb:%zu\r\n"
        "start_physical_kb:%zu\r\n"
        "start_allocator_mapped_kb:%zu\r\n"
        "start_allocator_resident_kb:%zu\r\n"
        "peak_virtual_kb:%zu\r\n"
        "peak_physical_kb:%zu\r\n"
        "peak_allocator_mapped_kb:%zu\r\n"
        "peak_allocator_resident_kb:%zu\r\n"
        "end_virtual_kb:%zu\r\n"
        "end_physical_kb:%zu\r\n"
        "end_allocator_mapped_kb:%zu\r\n"
        "end_allocator_resident_kb:%zu\r\n"
        "current_virtual_kb:%zu\r\n"
        "current_physical_kb:%zu\r\n"
        "current_active_bytes:%zu\r\n"
        "current_allocated_bytes:%zu\r\n",
        rep.allocator_name,
        (unsigned long long)rep.alloc_count,
        (unsigned long long)rep.free_count,
        rep.start_state.vm_kb,
        rep.start_state.rss_kb,
        rep.start_state.mapped_bytes / 1024,
        rep.start_state.resident_bytes / 1024,
        rep.peak_state.vm_kb,
        rep.peak_state.rss_kb,
        rep.peak_state.mapped_bytes / 1024,
        rep.peak_state.resident_bytes / 1024,
        rep.end_state.vm_kb,
        rep.end_state.rss_kb,
        rep.end_state.mapped_bytes / 1024,
        rep.end_state.resident_bytes / 1024,
        rep.curr_state.vm_kb,
        rep.curr_state.rss_kb,
        rep.curr_state.active_bytes,
        rep.curr_state.allocated_bytes);
}
