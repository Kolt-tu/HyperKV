#ifndef MEMPOOL_H
#define MEMPOOL_H

#include <stddef.h>
#include <stdint.h>

#define DENABLE_MEM0POOL     1

/* 内存分配器模式 */
#define KVS_ALLOC_SYSTEM     0   /* 系统默认 glibc malloc / free */
#define KVS_ALLOC_MEMPOOL    1   /* 自研分级内存池 pool_alloc / pool_free */
#define KVS_ALLOC_JEMALLOC   2   /* jemalloc 高性能分配器 */

/* 进程与分配器内存快照（开始状态、峰值状态、结束状态） */
typedef struct {
    size_t vm_kb;            /* 进程虚拟内存 VmSize (KB) */
    size_t rss_kb;           /* 进程物理内存 VmRSS (KB) */
    size_t hwm_kb;           /* 进程峰值物理内存 VmHWM (KB) */
    size_t peak_vm_kb;       /* 进程峰值虚拟内存 VmPeak (KB) */
    size_t active_bytes;     /* 分配器当前活跃分配字节数（净负载） */
    size_t allocated_bytes;  /* 分配器已分配含元数据字节数 */
    size_t mapped_bytes;     /* 分配器向操作系统申请/映射的虚拟内存字节数 (Chunk/Arena) */
    size_t resident_bytes;   /* 分配器实际驻留物理页字节数 */
} kvs_mem_sample_t;

typedef struct {
    int              allocator_mode;
    const char      *allocator_name;
    kvs_mem_sample_t start_state;   /* 开始状态 */
    kvs_mem_sample_t peak_state;    /* 峰值状态 */
    kvs_mem_sample_t end_state;     /* 结束状态 */
    kvs_mem_sample_t curr_state;    /* 当前实时状态 */
    uint64_t         alloc_count;   /* 累计分配次数 */
    uint64_t         free_count;    /* 累计释放次数 */
} kvs_mem_report_t;

/* 初始化与销毁内存池 */
int    pool_init(size_t initial_bytes);
void   pool_destroy(void);
void   pool_shrink(void);

/* 原始带 size 的内存池接口 */
void  *pool_alloc(size_t n);
void   pool_free(void *p, size_t n);
char  *pool_strdup(const char *s);
size_t pool_block_size(void);
size_t pool_capacity(void);
size_t pool_used_bytes(void);

/* 统一分配器管理接口（供 kvs_malloc / kvs_free 调用） */
void   kvs_mem_init(int mode);
void   kvs_mem_set_mode(int mode);
int    kvs_mem_get_mode(void);
const char *kvs_mem_mode_name(int mode);
int    kvs_mem_mode_from_string(const char *s);

void  *kvs_mem_alloc(size_t size);
void   kvs_mem_free(void *ptr);

/* 内存状态采样与三态报告 */
void   kvs_mem_sample_current(kvs_mem_sample_t *out);
void   kvs_mem_record_start(void);
void   kvs_mem_record_peak(void);
void   kvs_mem_record_end(void);
void   kvs_mem_get_report(kvs_mem_report_t *rep);
int    kvs_mem_format_info(char *buf, int size);

/* 在服务端内部或独立测试中直接运行三种分配器（系统内存 / 内存池 / jemalloc）对比测试 */
int    kvs_mem_run_comparison_bench(int count, char *out_buf, int out_size);

#endif // MEMPOOL_H
