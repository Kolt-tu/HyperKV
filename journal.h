#ifndef __KVS_JOURNAL_H__
#define __KVS_JOURNAL_H__

/*
 * 增量持久化（journal）落盘模块 —— 基于 io_uring
 *
 * 原来：每条写命令  fwrite + fflush + fsync，同步阻塞，QPS 被磁盘拖到几百~几千
 * 现在：
 *   1. 写命令只把 RESP 数据追加到内存缓冲区 j_active（memcpy，几十纳秒）
 *   2. 事件循环每轮 epoll_wait 之前（journal_before_sleep），把缓冲区里攒下的
 *      所有命令一次性交给 io_uring writev（一批命令一次系统调用），等数据进入内核页缓存
 *      （微秒级）后才发送这些命令的回复，保证进程崩溃不丢已回复的数据
 *   3. fsync 按策略执行（与 Redis appendfsync 相同）：
 *        always   每轮事件循环写完立即 fsync，并等待完成后才发送回复（最安全，最慢）
 *                 同一轮里的多条命令只 fsync 一次（组提交）
 *        everysec 每秒由 io_uring 异步 fsync 一次，不阻塞事件循环（默认，断电最多丢 1 秒数据）
 *        no       不主动 fsync，由操作系统决定何时落盘（最快）
 *
 * 只使用 IORING_OP_WRITEV / IORING_OP_FSYNC，Linux 5.1+ 即可（Ubuntu 20.04 的 5.4 内核可用）。
 * io_uring 初始化失败时自动退化为同步 pwrite + fdatasync，功能不受影响。
 */

#include <stddef.h>

#define JOURNAL_FSYNC_ALWAYS    0
#define JOURNAL_FSYNC_EVERYSEC  1
#define JOURNAL_FSYNC_NO        2

typedef struct {
    int                io_uring;        // 1 = 使用 io_uring，0 = 退化为同步写
    unsigned long long commands;        // 追加的命令条数
    unsigned long long writes;          // 完成的 writev 次数（每次包含一批命令）
    unsigned long long fsyncs;          // 完成的 fsync 次数
    unsigned long long bytes_written;   // 已写入内核的字节数
    unsigned long long pending_bytes;   // 还在内存缓冲区 / 正在写的字节数
    unsigned long long unsynced_bytes;  // 已写入内核但还没 fsync 的字节数
} journal_stats_t;

// 打开 journal 文件（启动时 journal 回放完成之后调用）
int  journal_open(const char *path, int fsync_policy);
// 追加一条已经编码好的 RESP 命令（只拷贝到内存缓冲区）
void journal_feed(const char *data, size_t len);
// 事件循环每轮 epoll_wait 前调用：提交写入 / fsync、回收完成事件
// 返回 epoll_wait 应使用的超时毫秒数（-1 表示可以无限等待）
int  journal_before_sleep(void);
// 阻塞直到所有数据写入并 fsync 到磁盘（退出时调用）
int  journal_flush_all(void);
void journal_close(void);
void journal_get_stats(journal_stats_t *st);

int  journal_fsync_from_string(const char *s);
const char *journal_fsync_to_string(int policy);

#endif
