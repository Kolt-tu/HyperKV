#ifndef __KVS_REPLICATION_H__
#define __KVS_REPLICATION_H__

/*
 * 主从复制
 *
 * 主机（role master）
 *   复制线程监听 repl_port。从机连上来发送 "SYNC\r\n" 后：
 *     1. 加数据锁 g_data_lock（此时主线程的所有命令暂停，数据是一个一致的时间点）
 *     2. 把全部数据编码成 RESP 命令（RSET/HSET/...）放进该从机的发送缓冲区，末尾加一条 SYNCDONE
 *     3. 把从机标记为在线，之后主线程的每条写命令都会追加到它的发送缓冲区
 *     4. 解锁
 *   快照和增量命令都由复制线程异步发送，主线程不会被慢从机阻塞。
 *   快照还没发完时主机上的新写入，会排在快照后面发给从机，不会丢失，也不会乱序。
 *
 * 从机（role slave）
 *   主线程照常对外提供读服务，写命令返回 READONLY。
 *   复制线程连接主机：清空本地数据 -> 发送 SYNC -> 逐条执行收到的命令流。
 *   断线后每秒重连一次，重连后重新全量同步。
 *
 * 线程安全：每条命令都在 g_data_lock 内执行（无竞争时加解锁只要几十纳秒）。
 */

#include <pthread.h>

extern pthread_mutex_t g_data_lock;
// 当前线程是否是从机的复制线程（它执行的写命令来自主机，不受只读限制）
extern __thread int tl_repl_apply;

// 主机：启动复制线程，监听 port
int  repl_master_start(const char *bind_ip, int port);
// 主机：主线程执行完一条写命令后调用，把 RESP 编码的命令追加给所有在线从机
void repl_feed(const char *data, size_t len);
// 主机：高频 SET 命令直接按 RESP 格式写入暂存缓冲（免中间拷贝）
void repl_feed_set(const char *key, size_t klen, const char *val, size_t vlen);
// 主机：将主线程暂存缓冲刷入在线从机发送队列（调用方需已持有 g_data_lock）
void repl_flush_stage_locked(void);
// 主机：主线程每轮事件循环调用，把本轮积攒的写命令交给复制线程发送（返回等待超时 ms，-1 表示无限等待）
int  repl_before_sleep(void);
int  repl_has_slaves(void);

// 从机：启动复制线程，连接主机
int  repl_slave_start(const char *master_ip, int master_port);
// 从机：收到 SYNCDONE（全量同步完成）时调用
void repl_slave_sync_done(void);

// 生成 INFO 中 # Replication 部分，返回写入的字节数
int  repl_info(char *buf, int size);

#endif
