#include "kvstore.h"
#include <stdint.h>

/*
 * Array 存储引擎（带内部 O(1) 开放寻址哈希加速索引）
 * 数据仍然连续存储在 elm->table[0 .. elm->total - 1] 中，
 * 同时通过内部哈希索引表与空闲槽位栈将 10w 级 SET/GET/MOD/DEL/EXIST 从 O(n) 提升至 O(1)。
 */

#define ARRAY_IDX_CAP   524288  /* 2^19，大于 2 * KVS_ARRAY_SIZE (262144)，负载因子 < 0.5 */
#define ARRAY_IDX_MASK  (ARRAY_IDX_CAP - 1)
#define IDX_EMPTY       (-1)
#define IDX_DELETED     (-2)

static int *g_array_hash_idx = NULL;
static int *g_array_free_stk = NULL;
static int  g_array_free_top = 0;

static inline uint32_t array_fnv1a(const char *key) {
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)key; *p; p++) {
        h ^= *p;
        h *= 16777619u;
    }
    return h;
}

static int array_find_slot(kvs_array_t *elm, const char *key, int *out_bucket) {
    if (!g_array_hash_idx || !elm->table) return -1;
    uint32_t h = array_fnv1a(key);
    int first_del = -1;
    for (uint32_t step = 0; step < ARRAY_IDX_CAP; step++) {
        int b = (int)((h + step) & ARRAY_IDX_MASK);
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

int kvs_array_create(kvs_array_t *elm) {
    if (!elm) return -1;
    if (elm->table) {
        return -1;
    }
    elm->table = (kvs_array_item_t *)kvs_malloc(KVS_ARRAY_SIZE * sizeof(kvs_array_item_t));
    if (!elm->table) return -1;
    memset(elm->table, 0, KVS_ARRAY_SIZE * sizeof(kvs_array_item_t));

    g_array_hash_idx = (int *)malloc(ARRAY_IDX_CAP * sizeof(int));
    g_array_free_stk = (int *)malloc(KVS_ARRAY_SIZE * sizeof(int));
    if (!g_array_hash_idx || !g_array_free_stk) {
        free(g_array_hash_idx);
        free(g_array_free_stk);
        g_array_hash_idx = NULL;
        g_array_free_stk = NULL;
        kvs_free(elm->table);
        elm->table = NULL;
        return -1;
    }
    memset(g_array_hash_idx, 0xFF, ARRAY_IDX_CAP * sizeof(int));
    g_array_free_top = 0;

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
    g_array_free_top = 0;
    elm->total = 0;
    elm->idx = 0;
    return 0;
}

int kvs_array_set(kvs_array_t *elm, char *key, char *value) {
    if (elm == NULL || key == NULL || value == NULL) return -1;

    int bucket = -1;
    int exist_slot = array_find_slot(elm, key, &bucket);
    if (exist_slot >= 0) return 1;

    int target_slot = -1;
    if (g_array_free_top > 0) {
        target_slot = g_array_free_stk[--g_array_free_top];
    } else {
        if (elm->total >= KVS_ARRAY_SIZE) return -1;
        target_slot = elm->total++;
    }

    size_t klen = strlen(key);
    size_t vlen = strlen(value);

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
        g_array_hash_idx[bucket] = target_slot;
    }
    return 0;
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
    }
    if (slot == elm->total - 1) {
        elm->total--;
    } else if (g_array_free_stk) {
        g_array_free_stk[g_array_free_top++] = slot;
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
        if (oldv && strlen(oldv) >= vlen) {
            memcpy(oldv, value, vlen + 1);
            return 0;
        }
        char *kvalue = (char *)kvs_malloc(vlen + 1);
        if (kvalue == NULL) return -2;
        memcpy(kvalue, value, vlen + 1);
        kvs_free(oldv);
        elm->table[exist_slot].value = kvalue;
        return 0;
    }

    int target_slot = -1;
    if (g_array_free_top > 0) {
        target_slot = g_array_free_stk[--g_array_free_top];
    } else {
        if (elm->total >= KVS_ARRAY_SIZE) return -1;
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
        g_array_hash_idx[bucket] = target_slot;
    }
    return 0;
}
