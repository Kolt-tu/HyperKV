#include "kvstore.h"
#include <strings.h>   // strcasecmp
#include <errno.h>
#include <sys/time.h>
#include <stdint.h>

#if ENABLE_ARRAY
 kvs_array_t global_array = {0};
#endif
#if ENABLE_RBTREE
 kvs_rbtree_t global_rbtree = {0};
#endif
#if ENABLE_HASH
kvs_hash_t global_hash = {0};
#endif
 #if ENABLE_SKIPTABLE
kvs_skiptable_t global_skiptable = {0};
#endif

bool flag_load = false;  // 正在从 snapshot/journal 恢复数据：不再写日志、不产生回复

void *kvs_malloc(size_t size){
    return malloc(size);
}
void kvs_free(void *ptr){
    return free(ptr);
}

/* =====================================================================
 * 一、存储引擎统一接口
 *    原来 4 个引擎 × 5 个命令 = 20 个 case，现在用一张表统一处理。
 *    RSET/HSET/SSET 这些命令名 = 前缀 + 基础命令名。
 * ===================================================================== */

typedef struct {
    const char *name;     // 引擎名，仅用于日志
    char        prefix;   // 命令前缀：array 无前缀，rbtree 'R'，hash 'H'，skiptable 'S'
    int   (*set)(char *key, char *value);
    char *(*get)(char *key);
    int   (*del)(char *key);
    int   (*mod)(char *key, char *value);
} kvs_engine_t;

// 用宏生成每个引擎的包装函数，避免重复手写
#define KVS_ENGINE_WRAP(tag, obj, fn)                                              \
    static int   tag##_set(char *k, char *v) { return fn##_set(&obj, k, v); }      \
    static char *tag##_get(char *k)          { return fn##_get(&obj, k); }         \
    static int   tag##_del(char *k)          { return fn##_del(&obj, k); }         \
    static int   tag##_mod(char *k, char *v) { return fn##_mod(&obj, k, v); }

#if ENABLE_ARRAY
KVS_ENGINE_WRAP(eng_array, global_array, kvs_array)
#endif
#if ENABLE_RBTREE
KVS_ENGINE_WRAP(eng_rbtree, global_rbtree, kvs_rbtree)
#endif
#if ENABLE_HASH
KVS_ENGINE_WRAP(eng_hash, global_hash, kvs_hash)
#endif
#if ENABLE_SKIPTABLE
KVS_ENGINE_WRAP(eng_skiptable, global_skiptable, kvs_skiptable)
#endif

// 下标顺序与 KVS_DEFAULT_ENGINE 的取值一致：0 array 1 rbtree 2 hash 3 skiptable
static kvs_engine_t g_engines[] = {
#if ENABLE_ARRAY
    { "array",     0,   eng_array_set,     eng_array_get,     eng_array_del,     eng_array_mod },
#else
    { NULL },
#endif
#if ENABLE_RBTREE
    { "rbtree",    'R', eng_rbtree_set,    eng_rbtree_get,    eng_rbtree_del,    eng_rbtree_mod },
#else
    { NULL },
#endif
#if ENABLE_HASH
    { "hash",      'H', eng_hash_set,      eng_hash_get,      eng_hash_del,      eng_hash_mod },
#else
    { NULL },
#endif
#if ENABLE_SKIPTABLE
    { "skiptable", 'S', eng_skiptable_set, eng_skiptable_get, eng_skiptable_del, eng_skiptable_mod },
#else
    { NULL },
#endif
};
#define KVS_ENGINE_COUNT ((int)(sizeof(g_engines) / sizeof(g_engines[0])))

/* =====================================================================
 * 二、回复缓冲区（RESP 格式输出）
 *    out->buf == NULL 表示丢弃回复（加载 snapshot/journal 时使用）
 * ===================================================================== */

typedef struct {
    char **buf;
    int   *len;
    int   *cap;
} kvs_out_t;

static int out_reserve(kvs_out_t *o, int need) {
    if (!o || !o->buf) return 0;
    if (*o->len + need <= *o->cap) return 0;
    int ncap = *o->cap > 0 ? *o->cap : 1024;
    while (ncap < *o->len + need) ncap *= 2;
    char *p = realloc(*o->buf, ncap);
    if (!p) return -1;
    *o->buf = p;
    *o->cap = ncap;
    return 0;
}

static void out_raw(kvs_out_t *o, const char *s, int n) {
    if (!o || !o->buf || n <= 0) return;
    if (out_reserve(o, n) < 0) return;
    memcpy(*o->buf + *o->len, s, n);
    *o->len += n;
}

static void out_fmt(kvs_out_t *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#include <stdarg.h>
static void out_fmt(kvs_out_t *o, const char *fmt, ...) {
    if (!o || !o->buf) return;
    char tmp[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n >= (int)sizeof(tmp)) n = sizeof(tmp) - 1;
    out_raw(o, tmp, n);
}

// +OK\r\n
static void out_status(kvs_out_t *o, const char *s) { out_fmt(o, "+%s\r\n", s); }
// -ERR xxx\r\n
static void out_error(kvs_out_t *o, const char *s)  { out_fmt(o, "-%s\r\n", s); }
// :1\r\n
static void out_int(kvs_out_t *o, long long v)      { out_fmt(o, ":%lld\r\n", v); }
// $-1\r\n  （key 不存在）
static void out_null(kvs_out_t *o)                   { out_raw(o, "$-1\r\n", 5); }
// $5\r\nhello\r\n
static void out_bulk(kvs_out_t *o, const char *s, int n) {
    out_fmt(o, "$%d\r\n", n);
    out_raw(o, s, n);
    out_raw(o, "\r\n", 2);
}

/* =====================================================================
 * 三、持久化：snapshot（全量）与 journal（增量）
 *    文件内容就是 RESP 命令，恢复时直接交给 kvs_protocol 重新执行。
 * ===================================================================== */

// 把一条命令以 RESP 格式写入文件（value 可为 NULL），不经过中间缓冲区，支持任意大小
static int resp_write_cmd(FILE *fp, const char *op, const char *key, const char *value) {
    int n;
    if (value) {
        n = fprintf(fp, "*3\r\n$%zu\r\n%s\r\n$%zu\r\n%s\r\n$%zu\r\n%s\r\n",
                    strlen(op), op, strlen(key), key, strlen(value), value);
    } else {
        n = fprintf(fp, "*2\r\n$%zu\r\n%s\r\n$%zu\r\n%s\r\n",
                    strlen(op), op, strlen(key), key);
    }
    return n < 0 ? -1 : 0;
}

// 把一条命令编码成 RESP 放进可增长的缓冲区（用于广播给从机）
static int resp_encode_cmd(char **buf, int *cap, const char *op, const char *key, const char *value) {
    size_t lo = strlen(op), lk = strlen(key), lv = value ? strlen(value) : 0;
    size_t need = lo + lk + lv + 64;
    if (need > (size_t)*cap) {
        char *p = realloc(*buf, need);
        if (!p) return -1;
        *buf = p;
        *cap = (int)need;
    }
    int n;
    if (value) {
        n = snprintf(*buf, *cap, "*3\r\n$%zu\r\n%s\r\n$%zu\r\n%s\r\n$%zu\r\n%s\r\n", lo, op, lk, key, lv, value);
    } else {
        n = snprintf(*buf, *cap, "*2\r\n$%zu\r\n%s\r\n$%zu\r\n%s\r\n", lo, op, lk, key);
    }
    return n;
}

/*
 * 遍历所有引擎的所有数据，每条数据回调一次 fn(op, key, value, arg)
 * op 是恢复这条数据用的命令名（SET/RSET/HSET/SSET），快照保存、主从全量同步、DBSIZE、DIGEST 都用它
 */
#if ENABLE_RBTREE
static void rbtree_foreach(rbtree_node *node, kvs_visit_fn fn, void *arg) {
    if (node == global_rbtree.nil) return;
    rbtree_foreach(node->left, fn, arg);          // 中序遍历，按 key 有序输出
    fn("RSET", node->key, (char *)node->value, arg);
    rbtree_foreach(node->right, fn, arg);
}
#endif

void kvs_foreach(kvs_visit_fn fn, void *arg) {
#if ENABLE_ARRAY
    for (int i = 0; i < global_array.total; i++) {
        if (global_array.table[i].key) fn("SET", global_array.table[i].key, global_array.table[i].value, arg);
    }
#endif
#if ENABLE_RBTREE
    rbtree_foreach(global_rbtree.root, fn, arg);
#endif
#if ENABLE_HASH
    for (int i = 0; i < global_hash.max_slots; i++) {
        for (hashnode_t *node = global_hash.nodes[i]; node; node = node->next) fn("HSET", node->key, node->value, arg);
    }
#endif
#if ENABLE_SKIPTABLE
    for (skiptable_node_t *cur = global_skiptable.header->forward[0]; cur; cur = cur->forward[0]) {
        fn("SSET", cur->key, cur->value, arg);
    }
#endif
}

static void snapshot_write_visit(const char *op, const char *key, const char *value, void *arg) {
    resp_write_cmd((FILE *)arg, op, key, value);
}

// 全量持久化：先写临时文件再 rename，保证中途崩溃不会破坏旧快照
int per_save_snapshot(void){
    char tmp_path[300];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", g_config.snapshot_file);
    FILE *fp = fopen(tmp_path, "wb");
    if (!fp) {
        LOG_ERROR("open %s failed: %s", tmp_path, strerror(errno));
        return -1;
    }
    kvs_foreach(snapshot_write_visit, fp);

    fflush(fp);            // 用户态缓冲区 -> 内核
    fsync(fileno(fp));     // 内核 -> 磁盘
    fclose(fp);
    if (rename(tmp_path, g_config.snapshot_file) != 0) {
        LOG_ERROR("rename %s -> %s failed: %s", tmp_path, g_config.snapshot_file, strerror(errno));
        return -1;
    }
    LOG_INFO("snapshot saved to %s", g_config.snapshot_file);
    return 0;
}

// 读整个文件，交给 kvs_protocol 重新执行一遍（不产生回复、不写日志）
static int per_load_file(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {           // 文件不存在 = 没有历史数据，正常启动
        LOG_INFO("%s not found, start with empty data", path);
        return 0;
    }

    fseek(fp, 0, SEEK_END);
    long length = ftell(fp);
    rewind(fp);
    if (length <= 0) { fclose(fp); return 0; }

    char *data = (char *)malloc(length + 1);
    if (!data) { fclose(fp); LOG_ERROR("malloc %ld bytes failed", length + 1); return -1; }
    length = fread(data, 1, length, fp);
    data[length] = '\0';
    fclose(fp);

    struct timeval t0, t1;
    gettimeofday(&t0, NULL);
    flag_load = true;
    int consumed = kvs_protocol(data, (int)length, NULL, NULL, NULL);
    flag_load = false;
    gettimeofday(&t1, NULL);

    if (consumed < 0) {
        LOG_ERROR("%s: 文件格式错误，只恢复了出错位置之前的数据", path);
    } else if (consumed < length) {
        LOG_WARN("%s: 末尾 %ld 字节不是完整命令，已忽略", path, length - consumed);
    }
    LOG_INFO("loaded %s: %ld bytes in %ld ms", path, length,
             (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_usec - t0.tv_usec) / 1000));
    free(data);
    return 0;
}

int per_load_snapshot(void) { return per_load_file(g_config.snapshot_file); }
int journal_replay(void)    { return per_load_file(g_config.journal_file); }

/*
 * 写命令执行成功后的传播：编码成 RESP 一次，
 *   journal 模式 -> 交给 journal 模块（io_uring 异步落盘）
 *   主机         -> 追加给所有在线从机（复制线程异步发送）
 * 加载数据时、从机上（数据本来就来自主机）都不传播。
 */
static void propagate(const char *cmd, const char *key, const char *value) {
    if (flag_load || g_config.role != KVS_ROLE_MASTER) return;
    if (!key || key[0] == '\0') return;

    char op[16];                 // 统一用大写命令名（redis-cli 里可能敲的是小写 set）
    int i = 0;
    for (; cmd[i] && i < (int)sizeof(op) - 1; i++) op[i] = toupper((unsigned char)cmd[i]);
    op[i] = '\0';

    static char *buf = NULL;
    static int   buf_cap = 0;
    int n = resp_encode_cmd(&buf, &buf_cap, op, key, value);
    if (n <= 0) return;
    if (g_config.persistence == KVS_PERSIST_JOURNAL) journal_feed(buf, n);
    repl_feed(buf, n);
}

/* =====================================================================
 * 四、命令执行
 * ===================================================================== */

// 从机只读：客户端发来的写命令直接拒绝（复制线程执行的主机命令除外）
static inline bool readonly_reject(kvs_out_t *o) {
    if (g_config.role == KVS_ROLE_SLAVE && !tl_repl_apply) {
        out_error(o, "READONLY You can't write against a read only replica.");
        return true;
    }
    return false;
}

// DBSIZE / DEBUG DIGEST 用到的遍历回调
static void count_visit(const char *op, const char *key, const char *value, void *arg) {
    (void)op; (void)key; (void)value;
    (*(long long *)arg)++;
}
static uint64_t fnv1a(uint64_t h, const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) { h ^= (unsigned char)s[i]; h *= 1099511628211ULL; }
    return h;
}
// 数据摘要：每条数据算一个哈希再异或，与遍历顺序无关。主从数据一致时摘要相同
static void digest_visit(const char *op, const char *key, const char *value, void *arg) {
    uint64_t h = 1469598103934665603ULL;
    h = fnv1a(h, op, strlen(op) + 1);
    h = fnv1a(h, key, strlen(key) + 1);
    h = fnv1a(h, value, strlen(value));
    *(uint64_t *)arg ^= h;
}

// 在 name 里匹配 "[前缀]基础命令"，返回引擎下标，未匹配返回 -1
//   SET -> 默认引擎；RSET -> rbtree；HSET -> hash；SSET -> skiptable
static int match_engine_cmd(const char *name, const char *base) {
    if (strcasecmp(name, base) == 0) return KVS_DEFAULT_ENGINE;
    for (int i = 0; i < KVS_ENGINE_COUNT; i++) {
        char p = g_engines[i].prefix;
        if (!p || !g_engines[i].name) continue;
        if ((name[0] == p || name[0] == p + 32) && strcasecmp(name + 1, base) == 0) return i;
    }
    return -1;
}

static void wrong_args(kvs_out_t *o, const char *cmd) {
    char msg[128];
    snprintf(msg, sizeof(msg), "ERR wrong number of arguments for '%s' command", cmd);
    out_error(o, msg);
}

// 执行一条已解析好的命令。argv[i] 都以 '\0' 结尾，argl[i] 是长度
static void kvs_execute(int argc, char **argv, int *argl, kvs_out_t *o) {
    const char *cmd = argv[0];
    int e;
    (void)argl;

    // ---------- 数据命令：SET/GET/DEL/MOD/EXIST(S)，带 R/H/S 前缀选择引擎 ----------
    if ((e = match_engine_cmd(cmd, "SET")) >= 0) {
        if (argc != 3) return wrong_args(o, cmd);
        if (readonly_reject(o)) return;
        kvs_engine_t *eng = &g_engines[e];
        // 与 Redis 一致：key 已存在则覆盖（四个引擎的 set 在 key 已存在时都返回 1）
        int ret = eng->set(argv[1], argv[2]);
        if (ret == 1) ret = eng->mod(argv[1], argv[2]);
        if (ret < 0) return out_error(o, "ERR set failed");
        propagate(cmd, argv[1], argv[2]);
        return out_status(o, "OK");
    }
    if ((e = match_engine_cmd(cmd, "GET")) >= 0) {
        if (argc != 2) return wrong_args(o, cmd);
        char *v = g_engines[e].get(argv[1]);
        if (!v) return out_null(o);
        return out_bulk(o, v, (int)strlen(v));
    }
    if ((e = match_engine_cmd(cmd, "DEL")) >= 0) {
        if (argc != 2) return wrong_args(o, cmd);
        if (readonly_reject(o)) return;
        kvs_engine_t *eng = &g_engines[e];
        // 先判断是否存在（各引擎 del 的返回值约定不统一，不直接依赖）
        if (!eng->get(argv[1])) return out_int(o, 0);
        eng->del(argv[1]);
        propagate(cmd, argv[1], NULL);
        return out_int(o, 1);
    }
    if ((e = match_engine_cmd(cmd, "MOD")) >= 0) {
        if (argc != 3) return wrong_args(o, cmd);
        if (readonly_reject(o)) return;
        kvs_engine_t *eng = &g_engines[e];
        if (!eng->get(argv[1])) return out_error(o, "ERR no such key");
        if (eng->mod(argv[1], argv[2]) < 0) return out_error(o, "ERR mod failed");
        propagate(cmd, argv[1], argv[2]);
        return out_status(o, "OK");
    }
    if ((e = match_engine_cmd(cmd, "EXIST")) >= 0 || (e = match_engine_cmd(cmd, "EXISTS")) >= 0) {
        if (argc != 2) return wrong_args(o, cmd);
        return out_int(o, g_engines[e].get(argv[1]) ? 1 : 0);
    }

    // ---------- 管理命令 ----------
    // INFO：运行状态，主要用来观察 journal 的批量写入效果
    if (strcasecmp(cmd, "INFO") == 0) {
        char info[4096];
        int n = snprintf(info, sizeof(info),
            "# Server\r\n"
            "role:%s\r\n"
            "port:%d\r\n"
            "# Persistence\r\n"
            "persistence:%s\r\n",
            g_config.role == KVS_ROLE_SLAVE ? "slave" : "master", g_config.port,
            g_config.persistence == KVS_PERSIST_JOURNAL ? "journal" : "snapshot");
        if (g_config.persistence == KVS_PERSIST_JOURNAL) {
            journal_stats_t st;
            journal_get_stats(&st);
            n += snprintf(info + n, sizeof(info) - n,
                "journal_fsync:%s\r\n"
                "journal_io_uring:%d\r\n"
                "journal_commands:%llu\r\n"
                "journal_writes:%llu\r\n"
                "journal_fsyncs:%llu\r\n"
                "journal_bytes_written:%llu\r\n"
                "journal_pending_bytes:%llu\r\n"
                "journal_unsynced_bytes:%llu\r\n",
                journal_fsync_to_string(g_config.journal_fsync), st.io_uring,
                st.commands, st.writes, st.fsyncs, st.bytes_written,
                st.pending_bytes, st.unsynced_bytes);
        }
        n += repl_info(info + n, sizeof(info) - n);
        return out_bulk(o, info, n);
    }
    if (strcasecmp(cmd, "DBSIZE") == 0) {
        long long cnt = 0;
        kvs_foreach(count_visit, &cnt);
        return out_int(o, cnt);
    }
    // DEBUG DIGEST：整个数据集的摘要（主从一致性校验用）
    if (strcasecmp(cmd, "DEBUG") == 0 && argc == 2 && strcasecmp(argv[1], "DIGEST") == 0) {
        uint64_t d = 0;
        kvs_foreach(digest_visit, &d);
        char hex[17];
        snprintf(hex, sizeof(hex), "%016llx", (unsigned long long)d);
        return out_bulk(o, hex, 16);
    }
    // SYNCDONE：主机在全量快照末尾发送的标记
    if (strcasecmp(cmd, "SYNCDONE") == 0) {
        if (tl_repl_apply) repl_slave_sync_done();
        return out_status(o, "OK");
    }
    if (strcasecmp(cmd, "SAVE") == 0) {
        if (argc != 1) return wrong_args(o, cmd);
        if (per_save_snapshot() != 0) return out_error(o, "ERR save failed");
        return out_status(o, "OK");
    }
    if (strcasecmp(cmd, "PING") == 0) {
        if (argc == 1) return out_status(o, "PONG");
        if (argc == 2) return out_bulk(o, argv[1], argl[1]);
        return wrong_args(o, cmd);
    }
    if (strcasecmp(cmd, "ECHO") == 0) {
        if (argc != 2) return wrong_args(o, cmd);
        return out_bulk(o, argv[1], argl[1]);
    }

    // ---------- 兼容 redis-cli / redis-benchmark 启动时发送的命令 ----------
    // redis-cli 连接时会发 COMMAND DOCS（用于命令补全），返回空数组即可
    if (strcasecmp(cmd, "COMMAND") == 0) {
        return out_raw(o, "*0\r\n", 4);
    }
    // CONFIG GET <配置项>：查询当前生效的配置（redis-benchmark 启动时也会发 CONFIG GET save / appendonly）
    if (strcasecmp(cmd, "CONFIG") == 0) {
        if (argc == 3 && strcasecmp(argv[1], "GET") == 0) {
            char val[300];
            if (config_get(argv[2], val, sizeof(val)) < 0) return out_raw(o, "*0\r\n", 4);  // 不存在的配置项：空数组
            out_raw(o, "*2\r\n", 4);
            out_bulk(o, argv[2], argl[2]);
            return out_bulk(o, val, (int)strlen(val));
        }
        return out_error(o, "ERR only CONFIG GET is supported");
    }
    // redis-cli -n <db> 会发 SELECT，这里只有一个库，直接返回 OK
    if (strcasecmp(cmd, "SELECT") == 0) {
        return out_status(o, "OK");
    }

    char msg[128];
    snprintf(msg, sizeof(msg), "ERR unknown command '%.64s'", cmd);
    out_error(o, msg);
}

/* =====================================================================
 * 五、RESP 协议解析
 *    支持两种格式：
 *      1) 多条批量（redis-cli/hiredis/redis-benchmark 都用这种）：
 *         *3\r\n$3\r\nSET\r\n$3\r\nkey\r\n$5\r\nvalue\r\n
 *      2) 内联命令（telnet/nc 手敲、redis-benchmark 的 PING_INLINE）：
 *         SET key value\r\n
 *    返回值：>0 本条命令占用的字节数；0 数据不完整（半包）；-1 格式错误
 *    解析成功后会把每个参数末尾的 '\r' 原地改成 '\0'，参数直接指向接收缓冲区，零拷贝。
 * ===================================================================== */

// 在 [p, end) 中解析 "数字\r\n"，成功返回 \r\n 之后的位置；不完整返回 NULL 且 *err=0；格式错返回 NULL 且 *err=1
static char *parse_line_int(char *p, char *end, long long *out, int *err) {
    char *cr = memchr(p, '\r', end - p);
    if (!cr || cr + 1 >= end) { *err = 0; return NULL; }       // 还没收到 \r\n
    if (cr[1] != '\n') { *err = 1; return NULL; }
    long long v = 0;
    int neg = 0;
    char *q = p;
    if (q < cr && *q == '-') { neg = 1; q++; }
    if (q == cr) { *err = 1; return NULL; }
    for (; q < cr; q++) {
        if (*q < '0' || *q > '9') { *err = 1; return NULL; }
        v = v * 10 + (*q - '0');
        if (v > (long long)KVS_MAX_BULK_LEN * 4) { *err = 1; return NULL; }
    }
    *out = neg ? -v : v;
    return cr + 2;
}

static int parse_multibulk(char *msg, int length, int *argc, char **argv, int *argl) {
    char *p = msg + 1;            // 跳过 '*'
    char *end = msg + length;
    int err = 0;
    long long n;

    p = parse_line_int(p, end, &n, &err);
    if (!p) return err ? -1 : 0;
    if (n <= 0) { *argc = 0; return (int)(p - msg); }   // *0 或 *-1：空命令，直接跳过
    if (n > KVS_MAX_ARGS) return -1;

    char *arg_end[KVS_MAX_ARGS];
    for (int i = 0; i < n; i++) {
        if (p >= end) return 0;
        if (*p != '$') return -1;
        long long len;
        p = parse_line_int(p + 1, end, &len, &err);
        if (!p) return err ? -1 : 0;
        if (len < 0 || len > KVS_MAX_BULK_LEN) return -1;
        if (end - p < len + 2) return 0;                // 数据还没收全（大 value 的关键）
        if (p[len] != '\r' || p[len + 1] != '\n') return -1;
        argv[i] = p;
        argl[i] = (int)len;
        arg_end[i] = p + len;
        p += len + 2;
    }
    // 整条命令都收齐了，再把各参数末尾的 '\r' 改成 '\0'
    for (int i = 0; i < n; i++) *arg_end[i] = '\0';
    *argc = (int)n;
    return (int)(p - msg);
}

static int parse_inline(char *msg, int length, int *argc, char **argv, int *argl) {
    char *nl = memchr(msg, '\n', length);
    if (!nl) return length > KVS_MAX_INLINE_LEN ? -1 : 0;
    int consumed = (int)(nl - msg) + 1;
    char *line_end = nl;
    if (line_end > msg && line_end[-1] == '\r') line_end--;
    *line_end = '\0';

    // 按空白切分
    int n = 0;
    char *p = msg;
    while (p < line_end) {
        while (p < line_end && (*p == ' ' || *p == '\t')) p++;
        if (p >= line_end) break;
        if (n >= KVS_MAX_ARGS) return -1;
        argv[n] = p;
        while (p < line_end && *p != ' ' && *p != '\t') p++;
        argl[n] = (int)(p - argv[n]);
        *p = '\0';
        p++;
        n++;
    }
    *argc = n;
    return consumed;
}

/*
 * 协议入口：解析 msg 中所有完整的命令并执行，回复依次追加到发送缓冲区
 * 支持 pipeline（一次收到多条命令）和半包（最后一条命令不完整时留到下次）
 * 返回消费的字节数；格式错误返回 -1（错误信息已写入回复）
 */
int kvs_protocol(char *msg, int length, char **wbuf, int *wlen, int *wsize) {
    kvs_out_t out = { wbuf, wlen, wsize };
    kvs_out_t *o = wbuf ? &out : NULL;
    if (!msg || length <= 0) return 0;

    int pos = 0;
    while (pos < length) {
        char *argv[KVS_MAX_ARGS];
        int   argl[KVS_MAX_ARGS];
        int   argc = 0;
        int   n;

        if (msg[pos] == '*') n = parse_multibulk(msg + pos, length - pos, &argc, argv, argl);
        else                 n = parse_inline(msg + pos, length - pos, &argc, argv, argl);

        if (n == 0) break;                     // 半包：等更多数据
        if (n < 0) {
            out_error(o, "ERR Protocol error");
            return -1;
        }
        pos += n;
        if (argc > 0) {
            // 每条命令在数据锁内执行：从机的复制线程、主机的全量同步都会访问同一份数据
            pthread_mutex_lock(&g_data_lock);
            kvs_execute(argc, argv, argl, o);
            pthread_mutex_unlock(&g_data_lock);
        }
    }
    return pos;
}


int init_kvengine(void){
#if ENABLE_ARRAY
    memset(&global_array, 0, sizeof(kvs_array_t));
    kvs_array_create(&global_array);
#endif

#if ENABLE_RBTREE
    memset(&global_rbtree, 0, sizeof(kvs_rbtree_t));
    kvs_rbtree_create(&global_rbtree);
#endif

#if ENABLE_HASH
    memset(&global_hash, 0, sizeof(kvs_hash_t));
    kvs_hash_create(&global_hash);
#endif

#if ENABLE_SKIPTABLE
    memset(&global_skiptable, 0, sizeof(kvs_skiptable_t));
    kvs_skiptable_create(&global_skiptable);
#endif
    return 0;
}

int dest_kvengine(void){
#if ENABLE_ARRAY
    kvs_array_destroy(&global_array);
#endif
#if ENABLE_RBTREE
    kvs_rbtree_destroy(&global_rbtree);
#endif
#if ENABLE_HASH
    kvs_hash_destroy(&global_hash);
#endif
#if ENABLE_SKIPTABLE
    kvs_skiptable_destroy(&global_skiptable);
#endif
    return 0;
}

/*
 * 退出流程
 *   信号处理函数里只设置一个标志（信号可能打断任何代码，在里面做文件读写不安全），
 *   事件循环被信号唤醒后在 kvs_before_sleep 里看到标志，再做真正的退出工作。
 */
static volatile sig_atomic_t g_shutdown_signal = 0;

static void handle_exit_signal(int signum) {
    g_shutdown_signal = signum;
}

// 清空所有数据（从机全量同步前调用，调用方需持有 g_data_lock）
void kvs_flush_all(void) {
    dest_kvengine();
    init_kvengine();
}

static void kvs_shutdown(int signum) {
    LOG_INFO("received signal %d, shutting down", signum);
    pthread_mutex_lock(&g_data_lock);          // 等复制线程手上的全量同步做完
    if (g_config.role == KVS_ROLE_SLAVE) {
        // 从机的数据来自主机，重启后会重新全量同步，不需要持久化；
        // 同一台机器上测试时也避免覆盖主机的快照文件
    } else if (g_config.persistence == KVS_PERSIST_SNAPSHOT) {
        per_save_snapshot();   // 快照模式：退出前自动保存一次（也可以随时发 SAVE 命令手动保存）
    } else {
        journal_close();       // journal 模式：把缓冲区剩余数据写完并 fsync
    }
    dest_kvengine();
    LOG_INFO("kvstore exit");
    exit(0);
}

// 网络层（reactor / io_uring / 协程）每轮等待事件之前调用，返回等待超时毫秒数（-1 表示无限等待）
int kvs_before_sleep(void) {
    if (g_shutdown_signal) kvs_shutdown(g_shutdown_signal);
    int timeout = -1;
    // 先落盘 journal，再把命令发给从机（与 Redis 相同的顺序）
    if (g_config.role == KVS_ROLE_MASTER && g_config.persistence == KVS_PERSIST_JOURNAL) timeout = journal_before_sleep();
    if (g_config.role == KVS_ROLE_MASTER) repl_before_sleep();
    return timeout;
}


static void usage(const char *prog) {
    printf("usage:\n");
    printf("  %s                      读取当前目录的 kvstore.conf（没有则使用默认配置）\n", prog);
    printf("  %s <配置文件>            例如 %s kvstore.conf\n", prog, prog);
    printf("  %s <port> <mode>        兼容旧用法，mode: 0->snapshot 1->journal\n", prog);
}

int main(int argc, char *argv[]){
    config_set_default();

    if (argc == 1) {
        if (access("kvstore.conf", F_OK) == 0 && config_load("kvstore.conf") != 0) return -1;
    } else if (argc == 2) {
        if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) { usage(argv[0]); return 0; }
        if (config_load(argv[1]) != 0) return -1;
    } else if (argc == 3) {
        // 旧用法：./kvstore 2000 0
        g_config.port = atoi(argv[1]);
        g_config.persistence = atoi(argv[2]) ? KVS_PERSIST_JOURNAL : KVS_PERSIST_SNAPSHOT;
        if (g_config.port <= 0 || g_config.port > 65535) { usage(argv[0]); return -1; }
    } else {
        usage(argv[0]);
        return -1;
    }

    log_init(g_config.loglevel, g_config.logfile);
    LOG_INFO("kvstore starting, pid %d", getpid());
    config_log();

    init_kvengine();

    if (g_config.role == KVS_ROLE_SLAVE) {
        // 从机：不加载本地持久化文件，数据全部来自主机的全量同步 + 增量命令
        LOG_INFO("role slave: persistence disabled, data comes from master %s:%d",
                 g_config.master_ip, g_config.master_port);
        if (repl_slave_start(g_config.master_ip, g_config.master_port) != 0) return -1;
    } else {
        if (g_config.persistence == KVS_PERSIST_SNAPSHOT) per_load_snapshot();
        else                                              journal_replay();

        if (g_config.persistence == KVS_PERSIST_JOURNAL &&
            journal_open(g_config.journal_file, g_config.journal_fsync) != 0) {
            return -1;
        }
        repl_master_start(g_config.bind, g_config.repl_port);
    }

    // 不设置 SA_RESTART：收到信号时 epoll_wait 立即返回 EINTR，事件循环马上处理退出
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_exit_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);    // Ctrl+C
    sigaction(SIGTERM, &sa, NULL);   // kill
    signal(SIGPIPE, SIG_IGN);        // 客户端断开后再 send 不会让进程被信号杀死

#if REACTOR_MAIN
    reactor_main(g_config.bind, g_config.port, kvs_protocol);
#endif
#if HOOK_MAIN
    hook_main(g_config.bind, g_config.port, kvs_protocol);
#endif
#if URING_MAIN
    uring_main(g_config.bind, g_config.port, kvs_protocol);
#endif
    return 0;
}
