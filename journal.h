#ifndef __KVS_JOURNAL_H__
#define __KVS_JOURNAL_H__

/*
 * 持久化落盘与 CRC32 校验模块 —— 基于 io_uring
 *
 * 1. 全量持久化 (Snapshot) 与 增量持久化 (Journal) 落盘均通过 io_uring (IORING_OP_WRITEV + IORING_OP_FSYNC) 完成。
 * 2. 增量持久化每条命令写入时自动封装 @CRC32:<hex>:<len>\r\n 校验帧头，确保宕机重启后通过 mmap 加载时能够逐帧验证数据完整性。
 */

#include <stddef.h>
#include <stdint.h>

#define JOURNAL_FSYNC_ALWAYS    0
#define JOURNAL_FSYNC_EVERYSEC  1
#define JOURNAL_FSYNC_NO        2

typedef struct {
    int                io_uring;        /* 1 = 使用 io_uring，0 = 退化为同步写 */
    unsigned long long commands;        /* 追加的命令条数 */
    unsigned long long writes;          /* 完成的 writev 次数（每次包含一批命令） */
    unsigned long long fsyncs;          /* 完成的 fsync 次数 */
    unsigned long long bytes_written;   /* 已写入内核的字节数 */
    unsigned long long pending_bytes;   /* 还在内存缓冲区 / 正在写的字节数 */
    unsigned long long unsynced_bytes;  /* 已写入内核但还没 fsync 的字节数 */
    uint32_t           running_crc32;   /* 增量日志累计 CRC32 校验值 */
} journal_stats_t;

/* IEEE 802.3 标准 CRC32 校验算法 */
uint32_t kvs_crc32(uint32_t crc, const void *buf, size_t len);

/* 使用 io_uring 将整个内存缓冲区写入文件并可选 fsync（供全量持久化 Snapshot 落盘使用） */
int  uring_write_file_all(int fd, const void *buf, size_t len, int do_fsync, int *used_uring_out);

/* 打开 journal 文件（启动时 journal 回放完成之后调用） */
int  journal_open(const char *path, int fsync_policy);
/* 追加一条已经编码好的 RESP 命令（自动附加 @CRC32 校验帧头并写入内存缓冲区） */
void journal_feed(const char *data, size_t len);
/* 事件循环每轮等待前调用：提交写入 / fsync、回收完成事件 */
int  journal_before_sleep(void);
/* 阻塞直到所有数据写入并 fsync 到磁盘 */
int  journal_flush_all(void);
void journal_close(void);
void journal_get_stats(journal_stats_t *st);

int  journal_fsync_from_string(const char *s);
const char *journal_fsync_to_string(int policy);

#endif
