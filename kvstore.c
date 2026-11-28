#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <malloc.h>
#include "kvstore.h"
#include <sched.h>
#include <unistd.h>
#include <strings.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <stdint.h>
#include <stdarg.h>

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

bool flag_load = false;  /* 正在从 snapshot/journal 恢复数据：不再写日志、不产生回复 */
static uint64_t g_replayed_cmds = 0;

/* 持久化运行统计（供 INFO 展示） */
static uint32_t           g_last_snap_crc32    = 0;
static unsigned long long g_last_snap_records  = 0;
static unsigned long long g_last_snap_bytes    = 0;
static int                g_last_snap_uring    = 1;
static int                g_last_load_mmap     = 1;
static uint32_t           g_last_load_crc32    = 0;
static unsigned long long g_last_load_records  = 0;

/* 全量快照增量追加状态（纯末尾追加走 O(delta) 增量写+CRC合并；有任何删改或非 array 写入则触发全量压缩） */
static int      g_snap_inc_fd        = -1;
static int      g_snap_need_full     = 1;
static int      g_snap_array_saved   = 0;
static uint64_t g_snap_record_count  = 0;
static uint64_t g_snap_payload_bytes = 0;
static uint32_t g_snap_payload_crc32 = 0;
static char    *g_snap_buf           = NULL;
static size_t   g_snap_buf_cap       = 0;

static void snap_reset_inc_state(int free_buf) {
    uring_snap_drain(1);
    if (g_snap_inc_fd >= 0) {
        close(g_snap_inc_fd);
        g_snap_inc_fd = -1;
    }
    g_snap_need_full     = 1;
    g_snap_array_saved   = 0;
    g_snap_record_count  = 0;
    g_snap_payload_bytes = 0;
    g_snap_payload_crc32 = 0;
    if (free_buf) {
        free(g_snap_buf);
        g_snap_buf     = NULL;
        g_snap_buf_cap = 0;
    }
}

static inline void snap_mark_full_dirty(void) {
    g_snap_need_full = 1;
}

void *kvs_malloc(size_t size) {
    return kvs_mem_alloc(size);
}

void kvs_free(void *ptr) {
    kvs_mem_free(ptr);
}

/* =====================================================================
 * 一、存储引擎统一接口
 * ===================================================================== */

typedef struct {
    const char *name;     /* 引擎名 */
    char        prefix;   /* 命令前缀：array 无前缀，rbtree 'R'，hash 'H'，skiptable 'S' */
    int   (*set)(char *key, char *value);
    char *(*get)(char *key);
    int   (*del)(char *key);
    int   (*mod)(char *key, char *value);
} kvs_engine_t;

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

static int engine_id_from_op(const char *op) {
    if (!op) return 0;
    if (strcasecmp(op, "SET") == 0)  return 0;
    if (strcasecmp(op, "RSET") == 0) return 1;
    if (strcasecmp(op, "HSET") == 0) return 2;
    if (strcasecmp(op, "SSET") == 0) return 3;
    return 0;
}

/* =====================================================================
 * 二、回复缓冲区（RESP 格式输出）
 * ===================================================================== */

typedef struct {
    kvs_chainbuf_t *cb;
} kvs_out_t;

static void out_raw(kvs_out_t *o, const char *s, int n) {
    if (!o || !o->cb || n <= 0) return;
    cb_append(o->cb, s, (size_t)n);
}

static void out_fmt(kvs_out_t *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void out_fmt(kvs_out_t *o, const char *fmt, ...) {
    if (!o || !o->cb) return;
    char tmp[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n >= (int)sizeof(tmp)) n = sizeof(tmp) - 1;
    out_raw(o, tmp, n);
}

static void out_status(kvs_out_t *o, const char *s) {
    if (!o || !o->cb || !s) return;
    if (s[0] == 'O' && s[1] == 'K' && s[2] == '\0') {
        cb_append(o->cb, "+OK\r\n", 5);
        return;
    }
    int n = (int)strlen(s);
    size_t avail = 0;
    char *dst = cb_reserve_write(o->cb, (size_t)(n + 3), &avail);
    if (!dst) return;
    dst[0] = '+';
    memcpy(dst + 1, s, (size_t)n);
    dst[1 + n] = '\r';
    dst[2 + n] = '\n';
    cb_commit_write(o->cb, (size_t)(n + 3));
}
static void out_error(kvs_out_t *o, const char *s)  { out_fmt(o, "-%s\r\n", s); }
static void out_int(kvs_out_t *o, long long v)      { out_fmt(o, ":%lld\r\n", v); }
static void out_null(kvs_out_t *o)                  { out_raw(o, "$-1\r\n", 5); }
static void out_bulk(kvs_out_t *o, const char *s, int n) {
    if (!o || !o->cb || n < 0) return;
    char hdr[32];
    int hlen = 0;
    hdr[hlen++] = '$';
    if (n == 0) {
        hdr[hlen++] = '0';
    } else {
        char digits[20];
        int d = 0, v = n;
        while (v > 0) {
            digits[d++] = (char)('0' + (v % 10));
            v /= 10;
        }
        while (d > 0) hdr[hlen++] = digits[--d];
    }
    hdr[hlen++] = '\r';
    hdr[hlen++] = '\n';
    size_t total = (size_t)hlen + (size_t)n + 2;
    size_t avail = 0;
    char *dst = cb_reserve_write(o->cb, total, &avail);
    if (!dst) return;
    memcpy(dst, hdr, (size_t)hlen);
    if (n > 0) memcpy(dst + hlen, s, (size_t)n);
    dst[hlen + n] = '\r';
    dst[hlen + n + 1] = '\n';
    cb_commit_write(o->cb, total);
}

/* =====================================================================
 * 三、持久化：
 *   1. 全量持久化 (Snapshot)：保存结构化数据集 (KVSS 二进制数据集 + CRC32 校验值)
 *      落盘使用 io_uring，加载使用 mmap。
 *   2. 增量持久化 (Journal) ：保存执行命令 (@CRC32:<hex>:<len>\r\n + RESP 命令)
 *      落盘使用 io_uring，加载使用 mmap。
 * ===================================================================== */

static inline int u64_to_dec(char *dst, size_t v) {
    char tmp[24];
    int len = 0;
    do {
        tmp[len++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v > 0);
    for (int i = 0; i < len; i++) {
        dst[i] = tmp[len - 1 - i];
    }
    return len;
}

static int resp_encode_cmd(char **buf, int *cap, const char *op, const char *key, const char *value) {
    size_t lo = strlen(op), lk = strlen(key), lv = value ? strlen(value) : 0;
    size_t need = lo + lk + lv + 96;
    if (need > (size_t)*cap) {
        char *p = (char *)realloc(*buf, need);
        if (!p) return -1;
        *buf = p;
        *cap = (int)need;
    }
    char *w = *buf;
    if (value) {
        memcpy(w, "*3\r\n$", 5); w += 5;
    } else {
        memcpy(w, "*2\r\n$", 5); w += 5;
    }
    w += u64_to_dec(w, lo);
    *w++ = '\r'; *w++ = '\n';
    memcpy(w, op, lo); w += lo;
    memcpy(w, "\r\n$", 3); w += 3;
    w += u64_to_dec(w, lk);
    *w++ = '\r'; *w++ = '\n';
    memcpy(w, key, lk); w += lk;
    if (value) {
        memcpy(w, "\r\n$", 3); w += 3;
        w += u64_to_dec(w, lv);
        *w++ = '\r'; *w++ = '\n';
        memcpy(w, value, lv); w += lv;
    }
    *w++ = '\r'; *w++ = '\n';
    return (int)(w - *buf);
}

#if ENABLE_RBTREE
static void rbtree_foreach(rbtree_node *node, kvs_visit_fn fn, void *arg) {
    if (!node || node == global_rbtree.nil) return;
    rbtree_foreach(node->left, fn, arg);
    fn("RSET", node->key, (char *)node->value, arg);
    rbtree_foreach(node->right, fn, arg);
}
#endif

void kvs_foreach(kvs_visit_fn fn, void *arg) {
#if ENABLE_ARRAY
    if (global_array.table) {
        for (int i = 0; i < global_array.total; i++) {
            if (global_array.table[i].key) fn("SET", global_array.table[i].key, global_array.table[i].value, arg);
        }
    }
#endif
#if ENABLE_RBTREE
    if (global_rbtree.root && global_rbtree.nil) {
        rbtree_foreach(global_rbtree.root, fn, arg);
    }
#endif
#if ENABLE_HASH
    if (global_hash.nodes) {
        for (int i = 0; i < global_hash.max_slots; i++) {
            for (hashnode_t *node = global_hash.nodes[i]; node; node = node->next) fn("HSET", node->key, node->value, arg);
        }
    }
#endif
#if ENABLE_SKIPTABLE
    if (global_skiptable.header) {
        for (skiptable_node_t *cur = global_skiptable.header->forward[0]; cur; cur = cur->forward[0]) {
            fn("SSET", cur->key, cur->value, arg);
        }
    }
#endif
}

typedef struct {
    char    *buf;
    size_t   len;
    size_t   cap;
    uint64_t count;
    int      err;
} snap_builder_t;

static int snap_buf_reserve(snap_builder_t *sb, size_t extra) {
    if (sb->err) return -1;
    if (sb->len + extra <= sb->cap) return 0;
    size_t ncap = sb->cap ? sb->cap * 2 : (256 * 1024);
    while (ncap < sb->len + extra) ncap *= 2;
    char *p = (char *)realloc(sb->buf, ncap);
    if (!p) {
        sb->err = 1;
        return -1;
    }
    sb->buf = p;
    sb->cap = ncap;
    return 0;
}

static int snap_append_bytes(snap_builder_t *sb, const void *data, size_t n) {
    if (snap_buf_reserve(sb, n) < 0) return -1;
    memcpy(sb->buf + sb->len, data, n);
    sb->len += n;
    return 0;
}

static void snap_append_kv(snap_builder_t *sb, uint8_t engine_id, const char *key, const char *value) {
    if (sb->err || !key || !value) return;
    size_t klen = strlen(key);
    size_t vlen = strlen(value);
    size_t need = sizeof(kvs_snap_record_hdr_t) + klen + vlen;
    if (snap_buf_reserve(sb, need) < 0) return;

    kvs_snap_record_hdr_t rec;
    rec.engine_id = engine_id;
    rec.key_len   = (uint32_t)klen;
    rec.val_len   = (uint32_t)vlen;

    char *w = sb->buf + sb->len;
    memcpy(w, &rec, sizeof(rec));
    w += sizeof(rec);
    memcpy(w, key, klen);
    w += klen;
    memcpy(w, value, vlen);
    sb->len += need;
    sb->count++;
}

static void snapshot_dataset_visit(const char *op, const char *key, const char *value, void *arg) {
    snap_append_kv((snap_builder_t *)arg, (uint8_t)engine_id_from_op(op), key, value);
}

static uint64_t get_epoch_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000);
}

/*
 * 全量持久化：
 *   1. 纯末尾追加且无删改/非 array 写入时：走增量追加快路径（只序列化新增 KV，Slice-by-8 续算 CRC + crc32_combine，io_uring 链表写尾/改头/fdatasync）
 *   2. 其余情况或首次保存：遍历四大引擎组装结构化二进制数据集，io_uring 写临时文件后原子 rename 替换
 */
int per_save_snapshot(void) {
    struct timeval t0, t1;
    gettimeofday(&t0, NULL);

#if ENABLE_ARRAY
    if (!g_snap_need_full && g_snap_inc_fd >= 0 && global_array.table &&
        global_array.total >= g_snap_array_saved) {
        struct stat st_path, st_fd;
        uint64_t expected_sz = sizeof(kvs_snap_header_t) + g_snap_payload_bytes + sizeof(kvs_snap_footer_t);
        if (stat(g_config.snapshot_file, &st_path) == 0 &&
            fstat(g_snap_inc_fd, &st_fd) == 0 &&
            st_path.st_ino == st_fd.st_ino &&
            (uint64_t)st_fd.st_size == expected_sz) {
            if (global_array.total == g_snap_array_saved) {
                uring_snap_drain(0);
                return 0;
            }
            snap_builder_t inc;
            memset(&inc, 0, sizeof(inc));
            inc.buf = g_snap_buf;
            inc.cap = g_snap_buf_cap;
            for (int i = g_snap_array_saved; i < global_array.total; i++) {
                if (global_array.table[i].key && global_array.table[i].value) {
                    snap_append_kv(&inc, 0, global_array.table[i].key, global_array.table[i].value);
                }
            }
            g_snap_buf = inc.buf;
            g_snap_buf_cap = inc.cap;
            if (inc.err) {
                LOG_ERROR("snapshot incremental buffer build failed");
                return -1;
            }
            if (inc.count == 0) {
                return 0;
            }

            size_t delta_payload_bytes = inc.len;
            uint32_t new_payload_crc = kvs_crc32(g_snap_payload_crc32, inc.buf, delta_payload_bytes);

            kvs_snap_header_t hdr;
            memset(&hdr, 0, sizeof(hdr));
            memcpy(hdr.magic, KVS_SNAP_MAGIC, 4);
            hdr.version       = KVS_SNAP_VERSION;
            hdr.timestamp_ms  = get_epoch_ms();
            hdr.record_count  = g_snap_record_count + inc.count;
            hdr.payload_bytes = g_snap_payload_bytes + (uint64_t)delta_payload_bytes;
            hdr.header_crc32  = kvs_crc32(0, &hdr, offsetof(kvs_snap_header_t, header_crc32));

            uint32_t hdr_crc = kvs_crc32(0, &hdr, sizeof(hdr));
            kvs_snap_footer_t ftr;
            ftr.data_crc32 = kvs_crc32_combine(hdr_crc, new_payload_crc, (size_t)hdr.payload_bytes);
            memcpy(ftr.end_magic, KVS_SNAP_END_MAGIC, 4);

            if (snap_append_bytes(&inc, &ftr, sizeof(ftr)) < 0) {
                g_snap_buf = inc.buf;
                g_snap_buf_cap = inc.cap;
                return -1;
            }
            g_snap_buf = inc.buf;
            g_snap_buf_cap = inc.cap;

            int used_uring = 0;
            off_t tail_off = (off_t)(sizeof(hdr) + g_snap_payload_bytes);
            if (uring_patch_snapshot_inc(g_snap_inc_fd, tail_off, inc.buf, inc.len,
                                         &hdr, sizeof(hdr), 1, &used_uring) == 0) {
                gettimeofday(&t1, NULL);
                long elapsed_ms = (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_usec - t0.tv_usec) / 1000);

                g_snap_array_saved   = global_array.total;
                g_snap_record_count  = hdr.record_count;
                g_snap_payload_bytes = hdr.payload_bytes;
                g_snap_payload_crc32 = new_payload_crc;

                g_last_snap_crc32   = ftr.data_crc32;
                g_last_snap_records = hdr.record_count;
                g_last_snap_bytes   = sizeof(hdr) + hdr.payload_bytes + sizeof(ftr);
                g_last_snap_uring   = used_uring;

                LOG_DEBUG("snapshot incremental append to %s (+%llu records, total=%llu, delta=%zu bytes, crc32=0x%08x, flush=%s) in %ld ms",
                          g_config.snapshot_file, (unsigned long long)inc.count,
                          (unsigned long long)hdr.record_count, delta_payload_bytes, ftr.data_crc32,
                          used_uring ? "io_uring_async_fsync" : "pwrite_fallback", elapsed_ms);
                return 0;
            }
        }
        snap_reset_inc_state(0);
    }
#endif

    snap_reset_inc_state(0);

    snap_builder_t sb;
    memset(&sb, 0, sizeof(sb));
    sb.buf = g_snap_buf;
    sb.cap = g_snap_buf_cap;

    size_t est = 0;
#if ENABLE_ARRAY
    if (global_array.total > 0) est += (size_t)global_array.total;
#endif
#if ENABLE_HASH
    if (global_hash.count > 0) est += (size_t)global_hash.count;
#endif
#if ENABLE_SKIPTABLE
    if (global_skiptable.count > 0) est += (size_t)global_skiptable.count;
#endif
    if (est > 0) {
        size_t max_bytes = 256ULL * 1024ULL * 1024ULL;
        size_t init_cap = (est <= (max_bytes - 4096) / 48) ? (est * 48 + 4096) : max_bytes;
        if (init_cap < 256 * 1024) init_cap = 256 * 1024;
        if (init_cap > sb.cap) {
            char *pre = (char *)realloc(sb.buf, init_cap);
            if (pre) {
                sb.buf = pre;
                sb.cap = init_cap;
            }
        }
    }

    /* 先预留文件头空间 */
    kvs_snap_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    if (snap_append_bytes(&sb, &hdr, sizeof(hdr)) < 0) {
        g_snap_buf = sb.buf;
        g_snap_buf_cap = sb.cap;
        return -1;
    }

    /* 收集全部数据集记录 */
    kvs_foreach(snapshot_dataset_visit, &sb);
    g_snap_buf = sb.buf;
    g_snap_buf_cap = sb.cap;
    if (sb.err) {
        LOG_ERROR("snapshot build dataset buffer failed");
        return -1;
    }

    size_t payload_bytes = sb.len - sizeof(kvs_snap_header_t);
    uint32_t payload_crc = kvs_crc32(0, sb.buf + sizeof(hdr), payload_bytes);

    /* 填充 Header 并计算 Header CRC32 */
    memcpy(hdr.magic, KVS_SNAP_MAGIC, 4);
    hdr.version       = KVS_SNAP_VERSION;
    hdr.timestamp_ms  = get_epoch_ms();
    hdr.record_count  = sb.count;
    hdr.payload_bytes = (uint64_t)payload_bytes;
    hdr.header_crc32  = kvs_crc32(0, &hdr, offsetof(kvs_snap_header_t, header_crc32));
    memcpy(sb.buf, &hdr, sizeof(hdr));

    /* 通过 Header CRC + Payload CRC 组合生成整文件校验 Footer（与全量连续计算按位一致） */
    uint32_t hdr_crc = kvs_crc32(0, &hdr, sizeof(hdr));
    kvs_snap_footer_t ftr;
    ftr.data_crc32 = kvs_crc32_combine(hdr_crc, payload_crc, payload_bytes);
    memcpy(ftr.end_magic, KVS_SNAP_END_MAGIC, 4);
    if (snap_append_bytes(&sb, &ftr, sizeof(ftr)) < 0) {
        g_snap_buf = sb.buf;
        g_snap_buf_cap = sb.cap;
        return -1;
    }
    g_snap_buf = sb.buf;
    g_snap_buf_cap = sb.cap;

    char tmp_path[300];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", g_config.snapshot_file);
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        LOG_ERROR("open %s failed: %s", tmp_path, strerror(errno));
        return -1;
    }

    int used_uring = 0;
    if (uring_write_file_all(fd, sb.buf, sb.len, 1, &used_uring) != 0) {
        LOG_ERROR("io_uring write snapshot %s failed", tmp_path);
        close(fd);
        return -1;
    }
    close(fd);

    if (rename(tmp_path, g_config.snapshot_file) != 0) {
        LOG_ERROR("rename %s -> %s failed: %s", tmp_path, g_config.snapshot_file, strerror(errno));
        return -1;
    }

    g_snap_inc_fd = open(g_config.snapshot_file, O_RDWR);
    if (g_snap_inc_fd >= 0) {
#if ENABLE_ARRAY
        g_snap_array_saved = global_array.total;
#else
        g_snap_array_saved = 0;
#endif
        g_snap_record_count  = sb.count;
        g_snap_payload_bytes = (uint64_t)payload_bytes;
        g_snap_payload_crc32 = payload_crc;
        g_snap_need_full     = 0;
    }

    gettimeofday(&t1, NULL);
    long elapsed_ms = (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_usec - t0.tv_usec) / 1000);

    g_last_snap_crc32   = ftr.data_crc32;
    g_last_snap_records = sb.count;
    g_last_snap_bytes   = sb.len;
    g_last_snap_uring   = used_uring;

    LOG_INFO("snapshot saved to %s (format=dataset, records=%llu, bytes=%zu, crc32=0x%08x, flush=%s) in %ld ms",
             g_config.snapshot_file, (unsigned long long)sb.count, sb.len, ftr.data_crc32,
             used_uring ? "io_uring" : "pwrite_fallback", elapsed_ms);
    return 0;
}

/*
 * 全量持久化加载（使用 mmap 内存映射 + CRC32 校验值验证）
 */
int per_load_snapshot(void) {
    snap_reset_inc_state(1);
    const char *path = g_config.snapshot_file;
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        LOG_INFO("snapshot %s not found, start with empty data", path);
        return 0;
    }

    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size <= 0) {
        close(fd);
        return 0;
    }
    size_t file_size = (size_t)st.st_size;

    void *map = mmap(NULL, file_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map == MAP_FAILED) {
        LOG_ERROR("mmap snapshot %s (%zu bytes) failed: %s", path, file_size, strerror(errno));
        close(fd);
        return -1;
    }

    struct timeval t0, t1;
    gettimeofday(&t0, NULL);
    flag_load = true;

    const char *base = (const char *)map;
    int ret_code = 0;

    /* 检查是否为 KVSS 二进制数据集格式 */
    if (file_size >= sizeof(kvs_snap_header_t) + sizeof(kvs_snap_footer_t) &&
        memcmp(base, KVS_SNAP_MAGIC, 4) == 0) {

        const kvs_snap_header_t *hdr = (const kvs_snap_header_t *)base;
        uint32_t calc_hdr_crc = kvs_crc32(0, hdr, offsetof(kvs_snap_header_t, header_crc32));
        if (calc_hdr_crc != hdr->header_crc32) {
            LOG_ERROR("snapshot %s header checksum mismatch: expected 0x%08x, got 0x%08x",
                      path, hdr->header_crc32, calc_hdr_crc);
            ret_code = -1;
            goto done;
        }

        size_t expected_size = sizeof(kvs_snap_header_t) + (size_t)hdr->payload_bytes + sizeof(kvs_snap_footer_t);
        if (file_size != expected_size) {
            LOG_ERROR("snapshot %s truncated or size mismatch: file=%zu, expected=%zu",
                      path, file_size, expected_size);
            ret_code = -1;
            goto done;
        }

        const kvs_snap_footer_t *ftr = (const kvs_snap_footer_t *)(base + sizeof(kvs_snap_header_t) + hdr->payload_bytes);
        if (memcmp(ftr->end_magic, KVS_SNAP_END_MAGIC, 4) != 0) {
            LOG_ERROR("snapshot %s invalid footer magic", path);
            ret_code = -1;
            goto done;
        }

        uint32_t calc_data_crc = kvs_crc32(0, base, sizeof(kvs_snap_header_t) + (size_t)hdr->payload_bytes);
        if (calc_data_crc != ftr->data_crc32) {
            LOG_ERROR("snapshot %s data checksum mismatch: expected 0x%08x, got 0x%08x",
                      path, ftr->data_crc32, calc_data_crc);
            ret_code = -1;
            goto done;
        }

        /* 校验通过，直接从 mmap 映射区加载数据集记录到对应存储引擎 */
        const char *p   = base + sizeof(kvs_snap_header_t);
        const char *end = p + hdr->payload_bytes;
        uint64_t loaded = 0;

        char *kbuf = NULL, *vbuf = NULL;
        size_t kcap = 0, vcap = 0;

        while (p + sizeof(kvs_snap_record_hdr_t) <= end && loaded < hdr->record_count) {
            kvs_snap_record_hdr_t rec;
            memcpy(&rec, p, sizeof(rec));
            p += sizeof(rec);

            if (p + rec.key_len + rec.val_len > end) {
                LOG_ERROR("snapshot %s corrupted record at index %llu", path, (unsigned long long)loaded);
                ret_code = -1;
                break;
            }

            if (rec.key_len + 1 > kcap) {
                kcap = (rec.key_len + 1 > 1024) ? (rec.key_len + 1) : 1024;
                kbuf = (char *)realloc(kbuf, kcap);
            }
            if (rec.val_len + 1 > vcap) {
                vcap = (rec.val_len + 1 > 4096) ? (rec.val_len + 1) : 4096;
                vbuf = (char *)realloc(vbuf, vcap);
            }

            memcpy(kbuf, p, rec.key_len);
            kbuf[rec.key_len] = '\0';
            p += rec.key_len;

            memcpy(vbuf, p, rec.val_len);
            vbuf[rec.val_len] = '\0';
            p += rec.val_len;

            int eid = (rec.engine_id < KVS_ENGINE_COUNT && g_engines[rec.engine_id].name) ? rec.engine_id : KVS_DEFAULT_ENGINE;
            int r = g_engines[eid].set(kbuf, vbuf);
            if (r == 1) g_engines[eid].mod(kbuf, vbuf);
            loaded++;
        }

        free(kbuf);
        free(vbuf);

        g_last_load_mmap    = 1;
        g_last_load_crc32   = ftr->data_crc32;
        g_last_load_records = loaded;
        g_last_snap_crc32   = ftr->data_crc32;
        g_last_snap_records = loaded;
        g_last_snap_bytes   = file_size;

        gettimeofday(&t1, NULL);
        LOG_INFO("loaded snapshot %s via mmap (format=dataset, records=%llu, bytes=%zu, crc32=0x%08x verified) in %ld ms",
                 path, (unsigned long long)loaded, file_size, ftr->data_crc32,
                 (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_usec - t0.tv_usec) / 1000));
    } else {
        /* 兼容旧版纯 RESP 快照文件 */
        char *copy = (char *)malloc(file_size + 1);
        if (copy) {
            memcpy(copy, base, file_size);
            copy[file_size] = '\0';
            kvs_protocol_mem(copy, (int)file_size);
            free(copy);
        }
        gettimeofday(&t1, NULL);
        LOG_INFO("loaded legacy snapshot %s via mmap (%zu bytes) in %ld ms",
                 path, file_size,
                 (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_usec - t0.tv_usec) / 1000));
    }

done:
    flag_load = false;
    munmap(map, file_size);
    close(fd);
    return ret_code;
}

/*
 * 增量持久化加载（使用 mmap 内存映射 + 整文件 CRC32 校验并重放执行命令）
 */
int journal_replay(void) {
    const char *path = g_config.journal_file;
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        LOG_INFO("journal %s not found, start with empty data", path);
        return 0;
    }

    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size <= 0) {
        close(fd);
        return 0;
    }
    size_t file_size = (size_t)st.st_size;

    /* 使用 MAP_PRIVATE 私有映射：在内存中允许原位打 '\0' 截断解析，不会回写磁盘文件 */
    void *map = mmap(NULL, file_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    if (map == MAP_FAILED) {
        LOG_ERROR("mmap journal %s (%zu bytes) failed: %s", path, file_size, strerror(errno));
        close(fd);
        return -1;
    }

    struct timeval t0, t1;
    gettimeofday(&t0, NULL);
    flag_load = true;

    const char *base = (const char *)map;
    size_t payload_len = file_size;
    int has_footer = 0;
    uint32_t expected_crc = 0;

    /* 检查文件尾部是否存在整文件 CRC32 校验尾部：#CRC32:<8位十六进制>
 (正好 17 字节) */
    if (file_size >= 17) {
        const char *tail = base + file_size - 17;
        if (memcmp(tail, "#CRC32:", 7) == 0 && tail[15] == 13 && tail[16] == 10) {
            char *endp = NULL;
            expected_crc = (uint32_t)strtoul(tail + 7, &endp, 16);
            if (endp == tail + 15) {
                has_footer = 1;
                payload_len = file_size - 17;
            }
        }
    }

    /* 核心校验：对整个文件的所有命令内容计算 CRC32 整体校验值 */
    uint32_t calc_crc = kvs_crc32(0, base, payload_len);

    if (has_footer) {
        if (calc_crc != expected_crc) {
            LOG_ERROR("journal %s: whole-file checksum mismatch (expected 0x%08x, got 0x%08x)",
                      path, expected_crc, calc_crc);
            flag_load = false;
            munmap(map, file_size);
            close(fd);
            return -1;
        }
        LOG_INFO("journal %s: whole-file checksum 0x%08x verified OK (%zu bytes)",
                 path, calc_crc, payload_len);
    } else {
        LOG_INFO("journal %s: raw RESP stream, whole-file CRC32=0x%08x (%zu bytes)",
                 path, calc_crc, payload_len);
    }

    /* 校验通过后，回放所有 RESP 指令流 */
    size_t pos = 0;
    uint64_t replayed_cmds = 0;
    g_replayed_cmds = 0;

    while (pos < payload_len) {
        int consumed = kvs_protocol_mem((char *)base + pos, (int)(payload_len - pos));
        if (consumed <= 0) {
            if (pos < payload_len) {
                LOG_WARN("journal %s: truncated incomplete command at tail offset %zu (%zu bytes remaining), ignored",
                         path, pos, payload_len - pos);
            }
            break;
        }
        pos += (size_t)consumed;
    }
    replayed_cmds = g_replayed_cmds;

    flag_load = false;
    munmap(map, file_size);
    close(fd);

    g_last_load_mmap    = 1;
    g_last_load_crc32   = calc_crc;
    g_last_load_records = replayed_cmds;

    gettimeofday(&t1, NULL);
    LOG_INFO("loaded journal %s via mmap (format=commands, commands=%llu, bytes=%zu, whole_file_crc32=0x%08x verified) in %ld ms",
             path, (unsigned long long)replayed_cmds, file_size, calc_crc,
             (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_usec - t0.tv_usec) / 1000));
    return 0;
}

static int g_ebpf_sync_active = 0;
static kvs_chainbuf_t *g_ebpf_slave_wbuf = NULL;

void kvs_conn_cleanup(kvs_chainbuf_t *wbuf) {
    if (wbuf && g_ebpf_slave_wbuf == wbuf) {
        g_ebpf_slave_wbuf = NULL;
    }
}

static inline void propagate(const char *cmd, const char *key, const char *value) {
    if (flag_load || g_config.role != KVS_ROLE_MASTER) return;
    int do_journal = (g_config.persistence == KVS_PERSIST_JOURNAL);
    int do_repl    = (!__atomic_load_n(&g_ebpf_sync_active, __ATOMIC_RELAXED) && repl_has_slaves());
    if (!do_journal && !do_repl) return;
    if (!key || key[0] == '\0') return;

    char op[16];
    int i = 0;
    for (; cmd[i] && i < (int)sizeof(op) - 1; i++) op[i] = toupper((unsigned char)cmd[i]);
    op[i] = '\0';

    static __thread char *buf = NULL;
    static __thread int   buf_cap = 0;
    int n = resp_encode_cmd(&buf, &buf_cap, op, key, value);
    if (n <= 0) return;
    if (do_journal) journal_feed(buf, (size_t)n);
    if (do_repl)    repl_feed(buf, (size_t)n);
}

static inline void propagate_set(const char *key, int klen, const char *value, int vlen) {
    if (flag_load || g_config.role != KVS_ROLE_MASTER) return;
    int do_journal = (g_config.persistence == KVS_PERSIST_JOURNAL);
    int do_repl    = (!__atomic_load_n(&g_ebpf_sync_active, __ATOMIC_RELAXED) && repl_has_slaves());
    if (!do_journal && !do_repl) return;
    if (!key || klen <= 0 || !value) return;

    if (do_journal && !do_repl) {
        journal_feed_set(key, (size_t)klen, value, (size_t)vlen);
        return;
    }
    if (do_repl && !do_journal) {
        repl_feed_set(key, (size_t)klen, value, (size_t)vlen);
        return;
    }

    static __thread char *buf = NULL;
    static __thread int   buf_cap = 0;
    int n = resp_encode_cmd(&buf, &buf_cap, "SET", key, value);
    if (n <= 0) return;
    if (do_journal) journal_feed(buf, (size_t)n);
    if (do_repl)    repl_feed(buf, (size_t)n);
}

/* =====================================================================
 * 四、命令执行（含 SET/GET/MOD/DEL/EXIST 及批量 MSET/MGET、MEMSTAT 等）
 * ===================================================================== */

static inline bool readonly_reject(kvs_out_t *o) {
    if (g_config.role == KVS_ROLE_SLAVE && !tl_repl_apply &&
        !(o && g_ebpf_slave_wbuf && o->cb == g_ebpf_slave_wbuf)) {
        out_error(o, "READONLY You can't write against a read only replica.");
        return true;
    }
    return false;
}

static void count_visit(const char *op, const char *key, const char *value, void *arg) {
    (void)op; (void)key; (void)value;
    (*(long long *)arg)++;
}

static uint64_t fnv1a(uint64_t h, const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) { h ^= (unsigned char)s[i]; h *= 1099511628211ULL; }
    return h;
}

static void digest_visit(const char *op, const char *key, const char *value, void *arg) {
    uint64_t h = 1469598103934665603ULL;
    h = fnv1a(h, op, strlen(op) + 1);
    h = fnv1a(h, key, strlen(key) + 1);
    h = fnv1a(h, value, strlen(value));
    *(uint64_t *)arg ^= h;
}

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

/* 构造指定引擎对应的单条 SET 命令名 */
static const char *engine_set_op_name(int e) {
    switch (e) {
    case 1:  return "RSET";
    case 2:  return "HSET";
    case 3:  return "SSET";
    default: return "SET";
    }
}

/*
 * 三种内存分配器（系统内存 / 内存池 / jemalloc）对比测试函数
 * 在相同的数据规模（如 10w 条 KV 数据）下，分别测试三种分配器的开始状态、峰值状态、结束状态的虚拟内存与物理内存
 */
int init_kvengine(void);
int dest_kvengine(void);
int kvs_mem_run_comparison_bench(int count, char *out_buf, int out_size) {
    if (count <= 0) count = 100000;
    int saved_mode = kvs_mem_get_mode();
    int pos = 0;

    pos += snprintf(out_buf + pos, out_size - pos,
        "========================================================================================\n"
        " Memory Allocator Benchmark (Workload: %d KV Pairs across Engines)\n"
        "========================================================================================\n"
        "%-10s | %-12s | %-18s | %-18s | %-18s\n"
        "%-10s | %-12s | %-18s | %-18s | %-18s\n"
        "----------------------------------------------------------------------------------------\n",
        count,
        "Allocator", "Metric", "Start State", "Peak State", "End State",
        "", "(Virtual/Phys)", "(KB / Alloc KB)", "(KB / Alloc KB)", "(KB / Alloc KB)");

    for (int m = KVS_ALLOC_SYSTEM; m <= KVS_ALLOC_JEMALLOC; m++) {
        dest_kvengine();
        kvs_mem_set_mode(m);
        init_kvengine();
        kvs_mem_record_start();

        char key[32], val[64];
        for (int i = 0; i < count; i++) {
            snprintf(key, sizeof(key), "mem_bench_key_%06d", i);
            snprintf(val, sizeof(val), "mem_bench_value_payload_%06d_abcdef", i);
            int eid = i & 3;
            if (g_engines[eid].name) {
                int r = g_engines[eid].set(key, val);
                if (r == 1) g_engines[eid].mod(key, val);
            }
        }
        kvs_mem_record_peak();

        for (int i = 0; i < count; i++) {
            snprintf(key, sizeof(key), "mem_bench_key_%06d", i);
            int eid = i & 3;
            if (g_engines[eid].name) {
                g_engines[eid].del(key);
            }
        }
        kvs_flush_all();
        kvs_mem_record_end();

        kvs_mem_report_t rep;
        kvs_mem_get_report(&rep);

        pos += snprintf(out_buf + pos, out_size - pos,
            "%-10s | Virtual (KB) | %8zu (%7zu) | %8zu (%7zu) | %8zu (%7zu)\n"
            "%-10s | Physical(KB) | %8zu (%7zu) | %8zu (%7zu) | %8zu (%7zu)\n"
            "----------------------------------------------------------------------------------------\n",
            rep.allocator_name,
            rep.start_state.vm_kb, rep.start_state.mapped_bytes / 1024,
            rep.peak_state.vm_kb,  rep.peak_state.mapped_bytes / 1024,
            rep.end_state.vm_kb,   rep.end_state.mapped_bytes / 1024,
            "",
            rep.start_state.rss_kb, rep.start_state.resident_bytes / 1024,
            rep.peak_state.rss_kb,  rep.peak_state.resident_bytes / 1024,
            rep.end_state.rss_kb,   rep.end_state.resident_bytes / 1024);
    }

    kvs_mem_set_mode(saved_mode);
    kvs_mem_record_start();
    return pos;
}

static void kvs_execute(int argc, char **argv, int *argl, kvs_out_t *o) {
    const char *cmd = argv[0];
    int e;

    /* 高频无锁健康检查/网络回显优先分发 */
    if (strcasecmp(cmd, "ECHO") == 0) {
        if (argc != 2) return wrong_args(o, cmd);
        return out_bulk(o, argv[1], argl[1]);
    }
    if (strcasecmp(cmd, "PING") == 0) {
        if (argc == 1) return out_raw(o, "+PONG\r\n", 7);
        if (argc == 2) return out_bulk(o, argv[1], argl[1]);
        return wrong_args(o, cmd);
    }

    /* ---------- 0. 默认引擎 SET/GET 零分支快速路径 ---------- */
    if ((cmd[0] == 'S' || cmd[0] == 's') && (cmd[1] == 'E' || cmd[1] == 'e') &&
        (cmd[2] == 'T' || cmd[2] == 't') && cmd[3] == '\0') {
        if (argc != 3) return wrong_args(o, cmd);
        if (readonly_reject(o)) return;
        int ret = kvs_array_upsert(&global_array, argv[1], argv[2]);
        if (ret < 0) return out_error(o, "ERR set failed");
        if (ret == 2) snap_mark_full_dirty();
        propagate_set(argv[1], argl[1], argv[2], argl[2]);
        return out_status(o, "OK");
    }
    if ((cmd[0] == 'G' || cmd[0] == 'g') && (cmd[1] == 'E' || cmd[1] == 'e') &&
        (cmd[2] == 'T' || cmd[2] == 't') && cmd[3] == '\0') {
        if (argc != 2) return wrong_args(o, cmd);
        char *v = kvs_array_get(&global_array, argv[1]);
        if (!v) return out_null(o);
        return out_bulk(o, v, (int)strlen(v));
    }

    /* ---------- 1. 单键数据命令：SET/GET/DEL/MOD/EXIST(S) ---------- */
    if ((e = match_engine_cmd(cmd, "SET")) >= 0) {
        if (argc != 3) return wrong_args(o, cmd);
        if (readonly_reject(o)) return;
        int ret = (e == 0) ? kvs_array_upsert(&global_array, argv[1], argv[2]) : g_engines[e].set(argv[1], argv[2]);
        if (ret == 1) ret = g_engines[e].mod(argv[1], argv[2]);
        if (ret < 0) return out_error(o, "ERR set failed");
        if (e != 0 || ret == 2) snap_mark_full_dirty();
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
        int ret = g_engines[e].del(argv[1]);
        if (ret == 1) return out_int(o, 0);
        if (ret < 0) return out_error(o, "ERR del failed");
        snap_mark_full_dirty();
        propagate(cmd, argv[1], NULL);
        return out_int(o, 1);
    }
    if ((e = match_engine_cmd(cmd, "MOD")) >= 0) {
        if (argc != 3) return wrong_args(o, cmd);
        if (readonly_reject(o)) return;
        int ret = g_engines[e].mod(argv[1], argv[2]);
        if (ret == 1) return out_error(o, "ERR no such key");
        if (ret < 0) return out_error(o, "ERR mod failed");
        snap_mark_full_dirty();
        propagate(cmd, argv[1], argv[2]);
        return out_status(o, "OK");
    }
    if ((e = match_engine_cmd(cmd, "EXIST")) >= 0 || (e = match_engine_cmd(cmd, "EXISTS")) >= 0) {
        if (argc != 2) return wrong_args(o, cmd);
        return out_int(o, g_engines[e].get(argv[1]) ? 1 : 0);
    }

    /* ---------- 2. 批量处理命令：MSET / MGET (支持 R/H/S 前缀) ---------- */
    if ((e = match_engine_cmd(cmd, "MSET")) >= 0) {
        if (argc < 3 || (argc % 2) == 0) return wrong_args(o, cmd);
        if (readonly_reject(o)) return;
        kvs_engine_t *eng = &g_engines[e];
        const char *single_op = engine_set_op_name(e);
        snap_mark_full_dirty();
        for (int i = 1; i < argc; i += 2) {
            int ret = eng->set(argv[i], argv[i + 1]);
            if (ret == 1) ret = eng->mod(argv[i], argv[i + 1]);
            if (ret < 0) return out_error(o, "ERR mset failed");
            propagate(single_op, argv[i], argv[i + 1]);
        }
        return out_status(o, "OK");
    }
    if ((e = match_engine_cmd(cmd, "MGET")) >= 0) {
        if (argc < 2) return wrong_args(o, cmd);
        kvs_engine_t *eng = &g_engines[e];
        out_fmt(o, "*%d\r\n", argc - 1);
        for (int i = 1; i < argc; i++) {
            char *v = eng->get(argv[i]);
            if (!v) out_null(o);
            else    out_bulk(o, v, (int)strlen(v));
        }
        return;
    }

    /* ---------- 3. 管理与监控命令 ---------- */
    if (strcasecmp(cmd, "INFO") == 0) {
        static __thread char info[8192];
        int n = snprintf(info, sizeof(info),
            "# Server\r\n"
            "role:%s\r\n"
            "port:%d\r\n"
            "network_model:%s\r\n"
            "allocator:%s\r\n"
            "# Persistence\r\n"
            "persistence:%s\r\n"
            "persistence_flush:io_uring\r\n"
            "persistence_load:mmap\r\n"
            "snapshot_format:dataset\r\n"
            "journal_format:commands\r\n"
            "snapshot_crc32:0x%08x\r\n"
            "snapshot_records:%llu\r\n"
            "last_load_crc32:0x%08x\r\n"
            "last_load_records:%llu\r\n",
            g_config.role == KVS_ROLE_SLAVE ? "slave" : "master",
            g_config.port,
            config_network_to_string(g_config.network),
            kvs_mem_mode_name(kvs_mem_get_mode()),
            g_config.persistence == KVS_PERSIST_JOURNAL ? "journal" : "snapshot",
            g_last_snap_crc32,
            g_last_snap_records,
            g_last_load_crc32,
            g_last_load_records);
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
                "journal_unsynced_bytes:%llu\r\n"
                "journal_crc32:0x%08x\r\n",
                journal_fsync_to_string(g_config.journal_fsync), st.io_uring,
                st.commands, st.writes, st.fsyncs, st.bytes_written,
                st.pending_bytes, st.unsynced_bytes, st.running_crc32);
        }
        n += kvs_mem_format_info(info + n, sizeof(info) - n);
        n += repl_info(info + n, sizeof(info) - n);
        return out_bulk(o, info, n);
    }

    if (strcasecmp(cmd, "MEMSTAT") == 0) {
        if (argc >= 2) {
            if (strcasecmp(argv[1], "START") == 0) {
                kvs_mem_record_start();
                return out_status(o, "OK");
            }
            if (strcasecmp(argv[1], "PEAK") == 0) {
                kvs_mem_record_peak();
                return out_status(o, "OK");
            }
            if (strcasecmp(argv[1], "END") == 0) {
                kvs_mem_record_end();
                return out_status(o, "OK");
            }
            if (strcasecmp(argv[1], "ALLOCATOR") == 0 && argc == 3) {
                int m = kvs_mem_mode_from_string(argv[2]);
                if (m < 0) return out_error(o, "ERR unknown allocator (use system/mempool/jemalloc)");
                snap_reset_inc_state(1);
                dest_kvengine();
                kvs_mem_set_mode(m);
                g_config.allocator = m;
                init_kvengine();
                kvs_mem_record_start();
                return out_status(o, "OK");
            }
            if (strcasecmp(argv[1], "BENCH") == 0) {
                int cnt = (argc >= 3) ? atoi(argv[2]) : 100000;
                static __thread char bench_out[4096];
                int blen = kvs_mem_run_comparison_bench(cnt, bench_out, sizeof(bench_out));
                return out_bulk(o, bench_out, blen);
            }
        }
        static __thread char mbuf[2048];
        int mlen = kvs_mem_format_info(mbuf, sizeof(mbuf));
        return out_bulk(o, mbuf, mlen);
    }

    if (strcasecmp(cmd, "FLUSHALL") == 0) {
        if (readonly_reject(o)) return;
        kvs_flush_all();
        kvs_mem_record_end();
        return out_status(o, "OK");
    }

    if (strcasecmp(cmd, "DBSIZE") == 0) {
        long long cnt = 0;
        kvs_foreach(count_visit, &cnt);
        return out_int(o, cnt);
    }

    if (strcasecmp(cmd, "DEBUG") == 0 && argc == 2 && strcasecmp(argv[1], "DIGEST") == 0) {
        uint64_t d = 0;
        kvs_foreach(digest_visit, &d);
        char hex[17];
        snprintf(hex, sizeof(hex), "%016llx", (unsigned long long)d);
        return out_bulk(o, hex, 16);
    }

    if (strcasecmp(cmd, "SYNCDONE") == 0) {
        if (tl_repl_apply) repl_slave_sync_done();
        return out_status(o, "OK");
    }

    if (strcasecmp(cmd, "SAVE") == 0) {
        if (argc != 1) return wrong_args(o, cmd);
        if (per_save_snapshot() != 0) return out_error(o, "ERR save failed");
        return out_status(o, "OK");
    }

    if (strcasecmp(cmd, "COMMAND") == 0) {
        return out_raw(o, "*0\r\n", 4);
    }

    if (strcasecmp(cmd, "CONFIG") == 0) {
        if (argc == 3 && strcasecmp(argv[1], "GET") == 0) {
            char val[300];
            if (config_get(argv[2], val, sizeof(val)) < 0) return out_raw(o, "*0\r\n", 4);
            out_raw(o, "*2\r\n", 4);
            out_bulk(o, argv[2], argl[2]);
            return out_bulk(o, val, (int)strlen(val));
        }
        return out_error(o, "ERR only CONFIG GET is supported");
    }

    if (strcasecmp(cmd, "SELECT") == 0) {
        return out_status(o, "OK");
    }

    if (strcasecmp(cmd, "REPLCONF") == 0) {
        if (argc == 3 && strcasecmp(argv[1], "EBPF") == 0) {
            int on = atoi(argv[2]) ? 1 : 0;
            __atomic_store_n(&g_ebpf_sync_active, on, __ATOMIC_RELAXED);
            if (g_config.role == KVS_ROLE_SLAVE) {
                g_ebpf_slave_wbuf = (on && o) ? o->cb : NULL;
            }
            LOG_INFO("ebpf_sync replication mode %s", on ? "ENABLED" : "DISABLED");
        }
        return out_status(o, "OK");
    }

    char msg[128];
    snprintf(msg, sizeof(msg), "ERR unknown command '%.64s'", cmd);
    out_error(o, msg);
}

/* =====================================================================
 * 五、RESP 协议解析
 * ===================================================================== */

static char *parse_line_int(char *p, char *end, long long *out, int *err) {
    char *cr = (char *)memchr(p, '\r', end - p);
    if (!cr || cr + 1 >= end) { *err = 0; return NULL; }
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
    char *p = msg + 1;
    char *end = msg + length;
    int err = 0;
    long long n;

    p = parse_line_int(p, end, &n, &err);
    if (!p) return err ? -1 : 0;
    if (n <= 0) { *argc = 0; return (int)(p - msg); }
    if (n > KVS_MAX_ARGS) return -1;

    static __thread char *arg_end[KVS_MAX_ARGS];
    for (int i = 0; i < n; i++) {
        if (p >= end) return 0;
        if (*p != '$') return -1;
        long long len;
        p = parse_line_int(p + 1, end, &len, &err);
        if (!p) return err ? -1 : 0;
        if (len < 0 || len > KVS_MAX_BULK_LEN) return -1;
        if (end - p < len + 2) return 0;
        if (p[len] != '\r' || p[len + 1] != '\n') return -1;
        argv[i] = p;
        argl[i] = (int)len;
        arg_end[i] = p + len;
        p += len + 2;
    }
    for (int i = 0; i < n; i++) *arg_end[i] = '\0';
    *argc = (int)n;
    return (int)(p - msg);
}

static int parse_inline(char *msg, int length, int *argc, char **argv, int *argl) {
    char *nl = (char *)memchr(msg, '\n', length);
    if (!nl) return length > KVS_MAX_INLINE_LEN ? -1 : 0;
    int consumed = (int)(nl - msg) + 1;
    char *line_end = nl;
    if (line_end > msg && line_end[-1] == '\r') line_end--;
    *line_end = '\0';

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

typedef struct {
    const kvs_cb_node_t *node;
    size_t               off;
    size_t               consumed;
} cb_cursor_t;

static void cb_cur_init(cb_cursor_t *cur, const kvs_chainbuf_t *cb) {
    const kvs_cb_node_t *n = cb ? cb->head : NULL;
    while (n && n->rpos == n->wpos) n = n->next;
    cur->node     = n;
    cur->off      = n ? n->rpos : 0;
    cur->consumed = 0;
}

static int cb_cur_getc(cb_cursor_t *cur, unsigned char *ch) {
    while (cur->node && cur->off >= cur->node->wpos) {
        cur->node = cur->node->next;
        cur->off  = cur->node ? cur->node->rpos : 0;
    }
    if (!cur->node) return 0;
    *ch = (unsigned char)cur->node->data[cur->off++];
    cur->consumed++;
    return 1;
}

static int cb_cur_skip(cb_cursor_t *cur, size_t n) {
    while (n > 0) {
        while (cur->node && cur->off >= cur->node->wpos) {
            cur->node = cur->node->next;
            cur->off  = cur->node ? cur->node->rpos : 0;
        }
        if (!cur->node) return 0;
        size_t avail = cur->node->wpos - cur->off;
        size_t step  = (n < avail) ? n : avail;
        cur->off      += step;
        cur->consumed += step;
        n             -= step;
    }
    return 1;
}

static int cb_cur_read_int(cb_cursor_t *cur, long long *out) {
    unsigned char c;
    if (!cb_cur_getc(cur, &c)) return 0;
    int neg = 0;
    long long v = 0;
    int digits = 0;
    if (c == '-') {
        neg = 1;
        if (!cb_cur_getc(cur, &c)) return 0;
    }
    while (c != '\r') {
        if (c < '0' || c > '9') return -1;
        v = v * 10 + (c - '0');
        digits++;
        if (v > (long long)KVS_MAX_BULK_LEN * 4) return -1;
        if (!cb_cur_getc(cur, &c)) return 0;
    }
    if (digits == 0) return -1;
    if (!cb_cur_getc(cur, &c)) return 0;
    if (c != '\n') return -1;
    *out = neg ? -v : v;
    return 1;
}

/* 零拷贝跨节点预扫描：1=完整命令并输出长度 *out_len，0=半包待收，-1=协议格式错误 */
static int cb_peek_resp_cmd(const kvs_chainbuf_t *cb, size_t *out_len) {
    cb_cursor_t cur;
    cb_cur_init(&cur, cb);
    unsigned char first;
    if (!cb_cur_getc(&cur, &first)) return 0;

    if (first == '*') {
        long long n = 0;
        int rc = cb_cur_read_int(&cur, &n);
        if (rc <= 0) return rc;
        if (n <= 0) {
            *out_len = cur.consumed;
            return 1;
        }
        if (n > KVS_MAX_ARGS) return -1;

        for (long long i = 0; i < n; i++) {
            unsigned char ch;
            if (!cb_cur_getc(&cur, &ch)) return 0;
            if (ch != '$') return -1;

            long long len = 0;
            rc = cb_cur_read_int(&cur, &len);
            if (rc <= 0) return rc;
            if (len < 0 || len > KVS_MAX_BULK_LEN) return -1;

            if (!cb_cur_skip(&cur, (size_t)len)) return 0;

            unsigned char cr, lf;
            if (!cb_cur_getc(&cur, &cr)) return 0;
            if (cr != '\r') return -1;
            if (!cb_cur_getc(&cur, &lf)) return 0;
            if (lf != '\n') return -1;
        }
        *out_len = cur.consumed;
        return 1;
    }

    size_t scanned = 1;
    if (first == '\n') {
        *out_len = 1;
        return 1;
    }
    const kvs_cb_node_t *node = cur.node;
    size_t off = cur.off;
    while (node) {
        if (off < node->wpos) {
            size_t avail = node->wpos - off;
            const char *nl = (const char *)memchr(node->data + off, '\n', avail);
            if (nl) {
                size_t delta = (size_t)(nl - (node->data + off)) + 1;
                if (scanned + delta - 1 > KVS_MAX_INLINE_LEN) return -1;
                *out_len = scanned + delta;
                return 1;
            }
            scanned += avail;
            if (scanned > KVS_MAX_INLINE_LEN) return -1;
        }
        node = node->next;
        off  = node ? node->rpos : 0;
    }
    return (scanned > KVS_MAX_INLINE_LEN) ? -1 : 0;
}

static int kvs_protocol_span(char *msg, int length, kvs_out_t *o, kvs_chainbuf_t *wbuf, int *locked) {
    if (!msg || length <= 0) return 0;

    static __thread char *argv[KVS_MAX_ARGS];
    static __thread int   argl[KVS_MAX_ARGS];

    int pos = 0;
    while (pos < length) {
        int argc = 0;
        int n;

        if (msg[pos] == '*') n = parse_multibulk(msg + pos, length - pos, &argc, argv, argl);
        else                 n = parse_inline(msg + pos, length - pos, &argc, argv, argl);

        if (n == 0) break;
        if (n < 0) {
            out_error(o, "ERR Protocol error");
            return -1;
        }
        pos += n;
        if (argc > 0) {
            if (flag_load) g_replayed_cmds++;
            const char *c0 = argv[0];
            if ((c0[0] == 'E' || c0[0] == 'e') && strcasecmp(c0, "ECHO") == 0) {
                if (argc != 2) wrong_args(o, c0);
                else out_bulk(o, argv[1], argl[1]);
            } else if ((c0[0] == 'P' || c0[0] == 'p') && strcasecmp(c0, "PING") == 0) {
                if (argc == 1) out_raw(o, "+PONG\r\n", 7);
                else if (argc == 2) out_bulk(o, argv[1], argl[1]);
                else wrong_args(o, c0);
            } else {
                if (!*locked) {
                    pthread_mutex_lock(&g_data_lock);
                    *locked = 1;
                }
                int is_ebpf_stream = (g_config.role == KVS_ROLE_SLAVE && g_ebpf_slave_wbuf &&
                                      wbuf == g_ebpf_slave_wbuf && strcasecmp(c0, "REPLCONF") != 0);
                if (is_ebpf_stream) {
                    int saved_repl = tl_repl_apply;
                    tl_repl_apply = 1;
                    kvs_execute(argc, argv, argl, NULL);
                    tl_repl_apply = saved_repl;
                } else {
                    kvs_execute(argc, argv, argl, o);
                }
            }
        }
    }
    return pos;
}

int kvs_protocol_cb(kvs_chainbuf_t *rbuf, kvs_chainbuf_t *wbuf) {
    if (!rbuf || cb_len(rbuf) == 0) return 0;
    kvs_out_t out = { wbuf };
    kvs_out_t *o = wbuf ? &out : NULL;

    size_t total_consumed = 0;
    int locked = 0;

    while (cb_len(rbuf) > 0) {
        size_t span_len = 0;
        char *span = cb_first_span(rbuf, &span_len);
        if (!span || span_len == 0) break;

        /* 长度超出 31 位范围时限定每次解析上限 */
        int parse_len = (span_len > (size_t)0x3fffffff) ? 0x3fffffff : (int)span_len;
        int n = kvs_protocol_span(span, parse_len, o, wbuf, &locked);
        if (n < 0) {
            if (locked) pthread_mutex_unlock(&g_data_lock);
            return -1;
        }
        if (n > 0) {
            cb_drain(rbuf, (size_t)n);
            total_consumed += (size_t)n;
            continue;
        }

        /* 当前首分片未构成完整命令：若所有未读字节均已位于该分片则确认为半包等待续传 */
        if (span_len == cb_len(rbuf)) break;

        /* 命令横跨多个链式节点：先只读探测完整指令长度，足够时再一次性 pullup 线性化 */
        size_t cmd_len = 0;
        int pk = cb_peek_resp_cmd(rbuf, &cmd_len);
        if (pk < 0) {
            if (locked) pthread_mutex_unlock(&g_data_lock);
            out_error(o, "ERR Protocol error");
            return -1;
        }
        if (pk == 0) break;

        if (!cb_pullup(rbuf, cmd_len)) {
            if (locked) pthread_mutex_unlock(&g_data_lock);
            out_error(o, "ERR Out of memory");
            return -1;
        }
    }

    if (locked) pthread_mutex_unlock(&g_data_lock);
    return (total_consumed > (size_t)0x7fffffff) ? 0x7fffffff : (int)total_consumed;
}

int kvs_protocol_mem(char *msg, int length) {
    int locked = 0;
    int n = kvs_protocol_span(msg, length, NULL, NULL, &locked);
    if (locked) pthread_mutex_unlock(&g_data_lock);
    return n;
}

int init_kvengine(void) {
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

int dest_kvengine(void) {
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

static volatile sig_atomic_t g_shutdown_signal = 0;

static void handle_exit_signal(int signum) {
    if (g_shutdown_signal) _exit(128 + signum);
    g_shutdown_signal = signum;
}

void kvs_flush_all(void) {
    snap_reset_inc_state(1);
    dest_kvengine();
    kvs_mem_flush_reset();
    init_kvengine();
}

static void kvs_shutdown(int signum) {
    LOG_INFO("received signal %d, shutting down", signum);
    pthread_mutex_lock(&g_data_lock);
    snap_reset_inc_state(1);
    uring_snap_close();
    if (g_config.role == KVS_ROLE_SLAVE) {
        /* 从机不写本地持久化文件 */
    } else {
        if (g_config.persistence == KVS_PERSIST_SNAPSHOT) {
            /* King演示规范：只做收到save指令保存，不做退出保存 */ // per_save_snapshot();
        } else {
            journal_close();
        }
    }
    dest_kvengine();
    kvs_mem_record_end();
    LOG_INFO("kvstore exit");
    exit(0);
}

int kvs_before_sleep(void) {
    if (g_shutdown_signal) kvs_shutdown(g_shutdown_signal);
    int timeout = -1;
    if (g_config.role == KVS_ROLE_MASTER && g_config.persistence == KVS_PERSIST_JOURNAL) {
        timeout = journal_before_sleep();
    }
    if (g_config.role == KVS_ROLE_MASTER) {
        int rt = repl_before_sleep();
        if (rt >= 0 && (timeout < 0 || rt < timeout)) timeout = rt;
    }
    return timeout;
}

static void usage(const char *prog) {
    printf("usage:\n");
    printf("  %s                      读取当前目录的 kvstore.conf（没有则使用默认配置）\n", prog);
    printf("  %s <配置文件>            例如 %s kvstore.conf\n", prog, prog);
    printf("  %s <port> <mode>        兼容旧用法，mode: 0->snapshot 1->journal\n", prog);
}

int main(int argc, char *argv[]) {
    config_set_default();

    if (argc == 1) {
        if (access("kvstore.conf", F_OK) == 0 && config_load("kvstore.conf") != 0) return -1;
    } else if (argc == 2) {
        if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) { usage(argv[0]); return 0; }
        if (config_load(argv[1]) != 0) return -1;
    } else if (argc == 3) {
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

    kvs_mem_init(g_config.allocator);
    init_kvengine();
    kvs_mem_record_start();

    if (g_config.role == KVS_ROLE_SLAVE) {
        LOG_INFO("role slave: persistence disabled, data comes from master %s:%d",
                 g_config.master_ip, g_config.master_port);
        if (repl_slave_start(g_config.master_ip, g_config.master_port) != 0) return -1;
    } else {
        if (g_config.persistence == KVS_PERSIST_SNAPSHOT) {
            if (per_load_snapshot() != 0) return -1;
        } else {
            if (journal_replay() != 0) return -1;
        }

        if (g_config.persistence == KVS_PERSIST_JOURNAL &&
            journal_open(g_config.journal_file, g_config.journal_fsync) != 0) {
            return -1;
        }
        repl_master_start(g_config.bind, g_config.repl_port);
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_exit_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    if (g_config.network == KVS_NET_REACTOR) {
        reactor_main(g_config.bind, g_config.port, kvs_protocol_cb);
    } else if (g_config.network == KVS_NET_URING) {
        uring_main(g_config.bind, g_config.port, kvs_protocol_cb);
    } else {
#if HOOK_MAIN
        hook_main(g_config.bind, g_config.port, kvs_protocol_cb);
#elif REACTOR_MAIN
        reactor_main(g_config.bind, g_config.port, kvs_protocol_cb);
#elif URING_MAIN
        uring_main(g_config.bind, g_config.port, kvs_protocol_cb);
#endif
    }
    return 0;
}
