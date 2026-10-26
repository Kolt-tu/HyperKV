#ifndef __KV_STORE_H__
#define __KV_STORE_H__

#include <signal.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <pthread.h>
#include <unistd.h>
#include <ctype.h>

#include "submodule/core/jemalloc_compat.h"
#include "server.h"
#include "mempool.h"
#include "replication.h"
#include "config.h"
#include "log.h"
#include "journal.h"

int kvs_protocol(char *msg, int length, char **wbuf, int *wlen, int *wsize);

/* 遍历所有数据：op 为恢复该数据用的命令名（SET/RSET/HSET/SSET） */
typedef void (*kvs_visit_fn)(const char *op, const char *key, const char *value, void *arg);
void kvs_foreach(kvs_visit_fn fn, void *arg);
/* 清空所有数据（调用方需持有 g_data_lock） */
void kvs_flush_all(void);
int  init_kvengine(void);
int  dest_kvengine(void);

/* 默认网络层采用 NtyCo 协程模型 (HOOK_MAIN = 1) */
#define REACTOR_MAIN    0
#define HOOK_MAIN       1
#define URING_MAIN      0

#define ENABLE_ARRAY     1
#define ENABLE_RBTREE    1
#define ENABLE_HASH      1
#define ENABLE_SKIPTABLE 1

#define SNAPSHOT_RES     1
#define JOURNAL_RES      1

/* 支持 MSET / MGET 等批量命令：单条命令最多支持 2048 个参数（即最多 1023 对 KV） */
#define KVS_MAX_ARGS        2048
#define KVS_MAX_BULK_LEN    (512 * 1024 * 1024)  /* 单个参数最大 512MB */
#define KVS_MAX_INLINE_LEN  (64 * 1024)          /* 内联命令单行最大 64KB */

/* 普通 SET/GET/DEL/MOD/EXIST 默认引擎：0=array 1=rbtree 2=hash 3=skiptable */
#define KVS_DEFAULT_ENGINE  0

/* 全量持久化二进制数据集文件格式定义（保存数据集 + CRC32 校验值） */
#define KVS_SNAP_MAGIC      "KVSS"
#define KVS_SNAP_END_MAGIC  "SVSK"
#define KVS_SNAP_VERSION    1

typedef struct __attribute__((packed)) {
    char     magic[4];         /* "KVSS" */
    uint32_t version;          /* 1 */
    uint64_t timestamp_ms;     /* 保存时间戳 (ms) */
    uint64_t record_count;     /* 数据集总记录数 */
    uint64_t payload_bytes;    /* 数据集记录区总字节数 */
    uint32_t header_crc32;     /* 头部字段 CRC32 校验值 */
} kvs_snap_header_t;

typedef struct __attribute__((packed)) {
    uint8_t  engine_id;        /* 0=array, 1=rbtree, 2=hash, 3=skiptable */
    uint32_t key_len;          /* Key 字节长度 */
    uint32_t val_len;          /* Value 字节长度 */
} kvs_snap_record_hdr_t;

typedef struct __attribute__((packed)) {
    uint32_t data_crc32;       /* 覆盖 Header + Payload 的整体 CRC32 校验值 */
    char     end_magic[4];     /* "SVSK" */
} kvs_snap_footer_t;

void *kvs_malloc(size_t size);
void  kvs_free(void *ptr);

/* ---------------- 1. Array 引擎 ---------------- */
#if ENABLE_ARRAY
typedef struct kvs_array_item_s {
    char *key;
    char *value;
} kvs_array_item_t;

#define KVS_ARRAY_SIZE    262144
typedef struct kvs_array_s {
    kvs_array_item_t *table;
    int idx;
    int total;
} kvs_array_t;

int   kvs_array_create(kvs_array_t *elm);
int   kvs_array_destroy(kvs_array_t *elm);
int   kvs_array_set(kvs_array_t *elm, char *key, char *value);
char *kvs_array_get(kvs_array_t *elm, char *key);
int   kvs_array_del(kvs_array_t *elm, char *key);
int   kvs_array_mod(kvs_array_t *elm, char *key, char *value);
int   kvs_array_exist(kvs_array_t *elm, char *key);
#endif

/* ---------------- 2. RBTree 引擎 ---------------- */
#if ENABLE_RBTREE
#define RED             1
#define BLACK           2
#define ENABLE_KEY_CHAR 1

#if ENABLE_KEY_CHAR
typedef char* KEY_TYPE;
#else
typedef int KEY_TYPE;
#endif

typedef struct _rbtree_node {
    unsigned char color;
    struct _rbtree_node *right;
    struct _rbtree_node *left;
    struct _rbtree_node *parent;
    KEY_TYPE key;
    void *value;
} rbtree_node;

typedef struct _rbtree {
    rbtree_node *root;
    rbtree_node *nil;
} kvs_rbtree_t;

int   kvs_rbtree_create(kvs_rbtree_t *elm);
void  kvs_rbtree_destroy(kvs_rbtree_t *elm);
int   kvs_rbtree_set(kvs_rbtree_t *elm, char *key, char *value);
char *kvs_rbtree_get(kvs_rbtree_t *elm, char *key);
int   kvs_rbtree_del(kvs_rbtree_t *elm, char *key);
int   kvs_rbtree_mod(kvs_rbtree_t *elm, char *key, char *value);
int   kvs_rbtree_exist(kvs_rbtree_t *elm, char *key);
#endif

/* ---------------- 3. Hash 引擎 ---------------- */
#if ENABLE_HASH
#define MAX_KEY_LEN         128
#define MAX_VALUE_LEN       100010
#define MAX_TABLE_SIZE      131072
#define ENABLE_KEY_POINTER  1

typedef struct hashnode_s {
#if ENABLE_KEY_POINTER
    char *key;
    char *value;
#else
    char key[MAX_KEY_LEN];
    char value[MAX_VALUE_LEN];
#endif
    struct hashnode_s *next;
} hashnode_t;

typedef struct hashtable_s {
    hashnode_t **nodes;
    int max_slots;
    int count;
} kvs_hash_t;

int   kvs_hash_create(kvs_hash_t *hash);
void  kvs_hash_destroy(kvs_hash_t *hash);
int   kvs_hash_set(kvs_hash_t *hash, char *key, char *value);
char *kvs_hash_get(kvs_hash_t *hash, char *key);
int   kvs_hash_mod(kvs_hash_t *hash, char *key, char *value);
int   kvs_hash_del(kvs_hash_t *hash, char *key);
int   kvs_hash_exist(kvs_hash_t *hash, char *key);
#endif

/* ---------------- 4. Skiptable 引擎 ---------------- */
#if ENABLE_SKIPTABLE
typedef struct skiptable_node {
    char *key;
    char *value;
    struct skiptable_node **forward;
    int level;
} skiptable_node_t;

typedef struct {
    skiptable_node_t *header;
    int level;
    int count;
    int max_level;
    float p;
} kvs_skiptable_t;

int   kvs_skiptable_create(kvs_skiptable_t *sl);
int   kvs_skiptable_set(kvs_skiptable_t *sl, const char *key, const char *value);
char *kvs_skiptable_get(kvs_skiptable_t *sl, const char *key);
int   kvs_skiptable_mod(kvs_skiptable_t *sl, const char *key, const char *value);
int   kvs_skiptable_del(kvs_skiptable_t *sl, const char *key);
void  kvs_skiptable_destroy(kvs_skiptable_t *sl);
int   kvs_skiptable_exist(kvs_skiptable_t *sl, const char *key);
#endif

#endif /* __KV_STORE_H__ */
