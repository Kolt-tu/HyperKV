#ifndef __KV_STORE_H__
#define __KV_STORE_H__
#include <signal.h>  // 需包含信号处理头文件
#include <stddef.h>  // 提供 size_t、NULL
#include <string.h>  // 提供 strlen、memset、stncpy、strcmp
#include <stdio.h>   // 提供 printf（解决 kvs_array.c 中 printf 未声明警告）
#include <stdlib.h> 
#include <assert.h>
#include <stdbool.h>
#include <pthread.h>
#include <jemalloc/jemalloc.h>
//#define JEMALLOC_MALLOC_DISABLED 1
#include "server.h"
#include "mempool.h"
#include "replication.h"
#include "config.h"
#include "log.h"
#include "journal.h"
#include <unistd.h>  // 用于 fsync、fileno 等函数
#include <ctype.h>  //isspace清洗命令行尾空白
int kvs_protocol(char *msg, int length, char **wbuf, int *wlen, int *wsize);

// 遍历所有数据：op 为恢复该数据用的命令名（SET/RSET/HSET/SSET）
typedef void (*kvs_visit_fn)(const char *op, const char *key, const char *value, void *arg);
void kvs_foreach(kvs_visit_fn fn, void *arg);
// 清空所有数据（调用方需持有 g_data_lock）
void kvs_flush_all(void);
int  init_kvengine(void);
int  dest_kvengine(void);

#define REACTOR_MAIN    1
#define HOOK_MAIN       0
#define URING_MAIN      0


#define ENABLE_ARRAY     1
#define ENABLE_RBTREE    1
#define ENABLE_HASH      1
#define ENABLE_SKIPTABLE 1

#define SNAPSHOT_RES     1
#define JOURNAL_RES      1
// 
#define KVS_MAX_ARGS        16                   // 一条命令最多参数个数
#define KVS_MAX_BULK_LEN    (512 * 1024 * 1024)  // 单个参数最大 512MB（与 Redis 一致）
#define KVS_MAX_INLINE_LEN  (64 * 1024)          // 内联命令（PING\r\n 这种）单行最大 64KB

// 普通 SET/GET/DEL/MOD/EXIST 使用哪个引擎：0=array 1=rbtree 2=hash 3=skiptable
// array 查找是 O(n)，用 redis-benchmark -r 压大量随机 key 时建议改成 2（hash）
#define KVS_DEFAULT_ENGINE  0

void *kvs_malloc(size_t size);
void kvs_free(void *ptr);
//array
#if ENABLE_ARRAY
typedef struct kvs_array_item_s{
    char *key;
    char *value;
}kvs_array_item_t;

#define KVS_ARRAY_SIZE    100010
typedef struct kvs_array_s{
    kvs_array_item_t *table;
    int idx;
    int total;
}kvs_array_t;

int kvs_array_create(kvs_array_t *elm);
int kvs_array_destroy(kvs_array_t *elm);


int kvs_array_set(kvs_array_t *elm, char *key,char *value);
char* kvs_array_get(kvs_array_t *elm, char *key);
int kvs_array_del(kvs_array_t *elm, char *key);
int kvs_array_mod(kvs_array_t *elm, char *key,char *value);
int kvs_array_exist(kvs_array_t *elm, char *key);


#endif
//rbtree
#if ENABLE_RBTREE


#define RED				1
#define BLACK 			2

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

int kvs_rbtree_create(kvs_rbtree_t *elm);
void kvs_rbtree_destroy(kvs_rbtree_t *elm);
int kvs_rbtree_set(kvs_rbtree_t *elm, char *key,char *value);
char* kvs_rbtree_get(kvs_rbtree_t *elm, char *key);
int kvs_rbtree_del(kvs_rbtree_t *elm, char *key);
int kvs_rbtree_mod(kvs_rbtree_t *elm, char *key,char *value);
int kvs_rbtree_exist(kvs_rbtree_t *elm, char *key);

#endif
//hash
#if ENABLE_RBTREE
#define MAX_KEY_LEN   		128
#define MAX_VALUE_LEN 		100010
#define MAX_TABLE_SIZE		1024
#define ENABLE_KEY_POINTER   1

typedef struct hashnode_s{
#if ENABLE_KEY_POINTER
    char *key;
	char *value;
#else
    char key[MAX_KEY_LEN];
	char value[MAX_VALUE_LEN];
#endif 
    struct hashnode_s *next;
}hashnode_t;

typedef struct hashtable_s{
	hashnode_t **nodes;
	int max_slots;
	int count;
}kvs_hash_t;



int kvs_hash_create(kvs_hash_t *hash);
void kvs_hash_destroy(kvs_hash_t *hash);
int kvs_hash_set(kvs_hash_t *hash, char *key, char *value);
char * kvs_hash_get(kvs_hash_t *hash, char *key);
int kvs_hash_mod(kvs_hash_t *hash, char *key, char *value) ;
int kvs_hash_del(kvs_hash_t *hash, char *key);
int kvs_hash_exist(kvs_hash_t *hash, char *key);

#endif

//skiptable
#if ENABLE_SKIPTABLE

// 跳表节点定义
typedef struct skiptable_node {
    char *key;
    char *value;
    struct skiptable_node **forward;  // 各层前进指针
    int level;                       // 节点当前层数
} skiptable_node_t;

// 跳表结构定义
typedef struct {
    skiptable_node_t *header;         // 表头节点
    int level;                       // 跳表当前最高层数
    int count;                       // 元素数量
    int max_level;                   // 最大允许层数
    float p;                         // 层数增长概率
} kvs_skiptable_t;

int kvs_skiptable_create(kvs_skiptable_t *sl) ;
int kvs_skiptable_set(kvs_skiptable_t *sl, const char *key, const char *value);
char* kvs_skiptable_get(kvs_skiptable_t *sl, const char *key);
int kvs_skiptable_mod(kvs_skiptable_t *sl, const char *key, const char *value);
int kvs_skiptable_del(kvs_skiptable_t *sl, const char *key);
void kvs_skiptable_destroy(kvs_skiptable_t *sl);
int kvs_skiptable_exist(kvs_skiptable_t *sl, const char *key);

#endif

#endif