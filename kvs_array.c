#include "kvstore.h"
#include <stdint.h>

/*
 * Array 存储引擎（带内部 O(1) 开放寻址哈希加速索引 + 动态倍增扩容）
 * 数据连续存储在 elm->table[0 .. elm->total - 1] 中，
 * 初始容量为 KVS_ARRAY_SIZE (262144)，写满时自动按 2 倍动态扩容并重建索引，突破容量限制。
 */

#define IDX_EMPTY       (-1)
#define IDX_DELETED     (-2)

static int     *g_array_hash_idx = NULL;
static size_t   g_array_idx_cap  = 0;
static uint32_t g_array_idx_mask = 0;
static size_t   g_array_deleted_cnt = 0;
static int     *g_array_free_stk = NULL;
static int      g_array_free_top = 0;

static inline uint32_t array_fnv1a(const char *key) {
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)key; *p; p++) {
        h ^= *p;
        h *= 16777619u;
    }
    return h;
}

static int array_find_slot(kvs_array_t *elm, const char *key, int *out_bucket) {
    if (!g_array_hash_idx || !elm->table || g_array_idx_cap == 0) return -1;
    uint32_t h = array_fnv1a(key);
    int first_del = -1;
    for (size_t step = 0; step < g_array_idx_cap; step++) {
        int b = (int)((h + step) & g_array_idx_mask);
        int slot = g_array_hash_idx[b];
        if (slot == IDX_EMPTY) {
            if (out_bucket) *out_bucket = (first_del >= 0) ? first_del : b;
            return -1;
        }
        if (slot == IDX_DELETED) {
            if (first_del < 0) first_del = b;
            continue;
        }
        if (elm->table[slot].key && strcmp(elm->table[slot].key, key) == 0) {
            if (out_bucket) *out_bucket = b;
            return slot;
        }
    }
    if (out_bucket) *out_bucket = first_del;
    return -1;
}

static void array_populate_index(const kvs_array_t *elm, int *idx_arr, size_t idx_cap) {
    memset(idx_arr, 0xFF, idx_cap * sizeof(int));
    uint32_t mask = (uint32_t)(idx_cap - 1);
    for (int i = 0; i < elm->total; i++) {
        if (!elm->table[i].key) continue;
        uint32_t h = array_fnv1a(elm->table[i].key);
        for (size_t step = 0; step < idx_cap; step++) {
            int b = (int)((h + step) & mask);
            if (idx_arr[b] == IDX_EMPTY) {
                idx_arr[b] = i;
                break;
            }
        }
    }
}

static void array_rehash_index(kvs_array_t *elm) {
    if (!g_array_hash_idx || !elm->table || g_array_idx_cap == 0) return;
    array_populate_index(elm, g_array_hash_idx, g_array_idx_cap);
    g_array_deleted_cnt = 0;
}

/* 当 table 写满时按 2 倍扩容，同时扩容空闲槽位栈并重建 2x 负载哈希索引 */
static int array_expand(kvs_array_t *elm) {
    int old_cap = elm->capacity > 0 ? elm->capacity : KVS_ARRAY_SIZE;
    if (old_cap > (1 << 28)) return -1;
    int new_cap = old_cap * 2;
    size_t new_idx_cap = (size_t)new_cap * 2;

    kvs_array_item_t *new_table = (kvs_array_item_t *)kvs_malloc((size_t)new_cap * sizeof(kvs_array_item_t));
    if (!new_table) return -1;
    memcpy(new_table, elm->table, (size_t)elm->total * sizeof(kvs_array_item_t));
    memset(new_table + elm->total, 0, (size_t)(new_cap - elm->total) * sizeof(kvs_array_item_t));

    int *new_stk = (int *)realloc(g_array_free_stk, (size_t)new_cap * sizeof(int));
    if (!new_stk) {
        kvs_free(new_table);
        return -1;
    }
    g_array_free_stk = new_stk;

    int *new_idx = (int *)malloc(new_idx_cap * sizeof(int));
    if (!new_idx) {
        kvs_free(new_table);
        return -1;
    }

    kvs_free(elm->table);
    elm->table = new_table;
    elm->capacity = new_cap;

    array_populate_index(elm, new_idx, new_idx_cap);

    free(g_array_hash_idx);
    g_array_hash_idx = new_idx;
    g_array_idx_cap = new_idx_cap;
    g_array_idx_mask = (uint32_t)(new_idx_cap - 1);
    g_array_deleted_cnt = 0;
    return 0;
}

static int array_insert_new_slot(kvs_array_t *elm, const char *key, const char *value, size_t vlen, int bucket, int *out_reused) {
    int target_slot = -1;
    int reused = (g_array_free_top > 0) ? 1 : 0;
    if (out_reused) *out_reused = reused;
    if (reused) {
        target_slot = g_array_free_stk[--g_array_free_top];
    } else {
        int cap = elm->capacity > 0 ? elm->capacity : KVS_ARRAY_SIZE;
        if (elm->total >= cap) {
            if (array_expand(elm) != 0) return -1;
            /* 扩容后哈希表重建，需重新计算新表的落位 bucket */
            bucket = -1;
            array_find_slot(elm, key, &bucket);
        }
        target_slot = elm->total++;
    }

    size_t klen = strlen(key);
    char *kcopy = (char *)kvs_malloc(klen + 1);
    if (kcopy == NULL) return -2;
    memcpy(kcopy, key, klen + 1);

    char *kvalue = (char *)kvs_malloc(vlen + 1);
    if (kvalue == NULL) {
        kvs_free(kcopy);
        return -2;
    }
    memcpy(kvalue, value, vlen + 1);

    elm->table[target_slot].key = kcopy;
    elm->table[target_slot].value = kvalue;
    if (bucket >= 0) {
        if (g_array_hash_idx[bucket] == IDX_DELETED && g_array_deleted_cnt > 0) {
            g_array_deleted_cnt--;
        }
        g_array_hash_idx[bucket] = target_slot;
    }
    return 0;
}

int kvs_array_create(kvs_array_t *elm) {
    if (!elm) return -1;
    if (elm->table) {
        return -1;
    }
    int init_cap = KVS_ARRAY_SIZE;
    size_t init_idx_cap = (size_t)init_cap * 2;

    elm->table = (kvs_array_item_t *)kvs_malloc((size_t)init_cap * sizeof(kvs_array_item_t));
    if (!elm->table) return -1;
    memset(elm->table, 0, (size_t)init_cap * sizeof(kvs_array_item_t));

    g_array_hash_idx = (int *)malloc(init_idx_cap * sizeof(int));
    g_array_free_stk = (int *)malloc((size_t)init_cap * sizeof(int));
    if (!g_array_hash_idx || !g_array_free_stk) {
        free(g_array_hash_idx);
        free(g_array_free_stk);
        g_array_hash_idx = NULL;
        g_array_free_stk = NULL;
        kvs_free(elm->table);
        elm->table = NULL;
        return -1;
    }
    memset(g_array_hash_idx, 0xFF, init_idx_cap * sizeof(int));
    g_array_idx_cap = init_idx_cap;
    g_array_idx_mask = (uint32_t)(init_idx_cap - 1);
    g_array_deleted_cnt = 0;
    g_array_free_top = 0;

    elm->capacity = init_cap;
    elm->idx = 0;
    elm->total = 0;
    return 0;
}

int kvs_array_destroy(kvs_array_t *elm) {
    if (!elm) return -1;
    if (elm->table) {
        for (int i = 0; i < elm->total; i++) {
            if (elm->table[i].key) {
                kvs_free(elm->table[i].key);
                elm->table[i].key = NULL;
            }
            if (elm->table[i].value) {
                kvs_free(elm->table[i].value);
                elm->table[i].value = NULL;
            }
        }
        kvs_free(elm->table);
        elm->table = NULL;
    }
    if (g_array_hash_idx) {
        free(g_array_hash_idx);
        g_array_hash_idx = NULL;
    }
    if (g_array_free_stk) {
        free(g_array_free_stk);
        g_array_free_stk = NULL;
    }
    g_array_idx_cap = 0;
    g_array_idx_mask = 0;
    g_array_deleted_cnt = 0;
    g_array_free_top = 0;
    elm->capacity = 0;
    elm->total = 0;
    elm->idx = 0;
    return 0;
}

int kvs_array_set(kvs_array_t *elm, char *key, char *value) {
    if (elm == NULL || key == NULL || value == NULL) return -1;

    int bucket = -1;
    int exist_slot = array_find_slot(elm, key, &bucket);
    if (exist_slot >= 0) return 1;

    return array_insert_new_slot(elm, key, value, strlen(value), bucket, NULL);
}

char *kvs_array_get(kvs_array_t *elm, char *key) {
    if (elm == NULL || key == NULL) return NULL;
    int slot = array_find_slot(elm, key, NULL);
    if (slot < 0) return NULL;
    return elm->table[slot].value;
}

int kvs_array_del(kvs_array_t *elm, char *key) {
    if (elm == NULL || key == NULL) return -1;
    int bucket = -1;
    int slot = array_find_slot(elm, key, &bucket);
    if (slot < 0) return 1;

    kvs_free(elm->table[slot].key);
    elm->table[slot].key = NULL;
    kvs_free(elm->table[slot].value);
    elm->table[slot].value = NULL;

    if (bucket >= 0) {
        g_array_hash_idx[bucket] = IDX_DELETED;
        g_array_deleted_cnt++;
    }
    if (slot == elm->total - 1) {
        elm->total--;
    } else if (g_array_free_stk) {
        g_array_free_stk[g_array_free_top++] = slot;
    }
    if (g_array_idx_cap > 0 && g_array_deleted_cnt > (g_array_idx_cap >> 2)) {
        array_rehash_index(elm);
    }
    return 0;
}

int kvs_array_mod(kvs_array_t *elm, char *key, char *value) {
    if (elm == NULL || key == NULL || value == NULL) return -1;
    int slot = array_find_slot(elm, key, NULL);
    if (slot < 0) return 1;

    size_t vlen = strlen(value);
    char *kvalue = (char *)kvs_malloc(vlen + 1);
    if (kvalue == NULL) return -2;
    memcpy(kvalue, value, vlen + 1);

    kvs_free(elm->table[slot].value);
    elm->table[slot].value = kvalue;
    return 0;
}

int kvs_array_exist(kvs_array_t *elm, char *key) {
    if (elm == NULL || key == NULL) return -1;
    return (array_find_slot(elm, key, NULL) >= 0) ? 0 : 1;
}

int kvs_array_upsert(kvs_array_t *elm, char *key, char *value) {
    if (elm == NULL || key == NULL || value == NULL) return -1;

    int bucket = -1;
    int exist_slot = array_find_slot(elm, key, &bucket);
    size_t vlen = strlen(value);

    if (exist_slot >= 0) {
        char *oldv = elm->table[exist_slot].value;
        if (oldv) {
            size_t old_len = strlen(oldv);
            if (old_len == vlen && memcmp(oldv, value, vlen) == 0) {
                return 3; /* 值未变化，不触发快照标脏 */
            }
            if (old_len >= vlen) {
                memcpy(oldv, value, vlen + 1);
                return 2;
            }
        }
        char *kvalue = (char *)kvs_malloc(vlen + 1);
        if (kvalue == NULL) return -2;
        memcpy(kvalue, value, vlen + 1);
        kvs_free(oldv);
        elm->table[exist_slot].value = kvalue;
        return 2;
    }

    int reused = 0;
    int rc = array_insert_new_slot(elm, key, value, vlen, bucket, &reused);
    if (rc < 0) return rc;
    return reused ? 2 : 0;
}
