#include "kvstore.h"
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

static uint64_t g_skip_rng = 0;

static inline uint32_t _skip_rand32(void) {
    uint64_t x = g_skip_rng;
    if (x == 0) x = 0x9e3779b97f4a7c15ULL;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    g_skip_rng = x;
    return (uint32_t)((x * 0x2545F4914F6CDD1DULL) >> 32);
}

// 生成随机层数
static int _random_level(kvs_skiptable_t *sl) {
    int level = 1;
    uint32_t thresh = (uint32_t)(sl->p * 100.0);
    while ((_skip_rand32() % 100u) < thresh && level < sl->max_level) {
        level++;
    }
    return level;
}

// 创建新节点
static skiptable_node_t *_create_node(const char *key, const char *value, int level) {
    skiptable_node_t *node = (skiptable_node_t *)kvs_malloc(sizeof(skiptable_node_t));
    if (!node) return NULL;

    // 分配并复制key
    node->key = (char *)kvs_malloc(strlen(key) + 1);
    if (!node->key) {
        kvs_free(node);
        return NULL;
    }
    strcpy(node->key, key);

    // 分配并复制value
    node->value = (char *)kvs_malloc(strlen(value) + 1);
    if (!node->value) {
        kvs_free(node->key);
        kvs_free(node);
        return NULL;
    }
    strcpy(node->value, value);

    // 分配前进指针数组
    node->forward = (skiptable_node_t **)kvs_malloc(sizeof(skiptable_node_t *) * level);
    if (!node->forward) {
        kvs_free(node->value);
        kvs_free(node->key);
        kvs_free(node);
        return NULL;
    }

    node->level = level;
    return node;
}

// 初始化跳表
int kvs_skiptable_create(kvs_skiptable_t *sl) {
    if (!sl) return -1;
    sl->max_level = 32;  // 与 update[32] 匹配的最大层数
    sl->p = 0.5;         // 概率因子
    sl->level = 1;
    sl->count = 0;

    // 创建表头节点
    sl->header = (skiptable_node_t *)kvs_malloc(sizeof(skiptable_node_t));
    if (!sl->header) return -1;

    sl->header->forward = (skiptable_node_t **)kvs_malloc(
        sizeof(skiptable_node_t *) * sl->max_level);
    if (!sl->header->forward) {
        kvs_free(sl->header);
        return -1;
    }

    // 初始化表头指针
    for (int i = 0; i < sl->max_level; i++) {
        sl->header->forward[i] = NULL;
    }
    sl->header->key = NULL;
    sl->header->value = NULL;
    sl->header->level = sl->max_level;

    if (g_skip_rng == 0) {
        g_skip_rng = ((uint64_t)time(NULL) << 32) ^ (uintptr_t)sl ^ 0x9e3779b97f4a7c15ULL;
        if (g_skip_rng == 0) g_skip_rng = 0x9e3779b97f4a7c15ULL;
    }
    return 0;
}

// 销毁跳表
void kvs_skiptable_destroy(kvs_skiptable_t *sl) {
    if (!sl || !sl->header) return;

    skiptable_node_t *current = sl->header->forward[0];
    skiptable_node_t *next;

    // 释放所有数据节点
    while (current) {
        next = current->forward[0];
        kvs_free(current->key);
        kvs_free(current->value);
        kvs_free(current->forward);
        kvs_free(current);
        current = next;
    }

    // 释放表头
    kvs_free(sl->header->forward);
    kvs_free(sl->header);
    sl->header = NULL;
    sl->count = 0;
    sl->level = 0;
}

// 插入键值对
int kvs_skiptable_set(kvs_skiptable_t *sl, const char *key, const char *value) {
    if (!sl || !sl->header || !key || !value) return -1;
    skiptable_node_t *update[32];  // 记录各层需要更新的节点
    skiptable_node_t *current = sl->header;

    // 从最高层开始查找
    for (int i = sl->level - 1; i >= 0; i--) {
        while (current->forward[i] && strcmp(current->forward[i]->key, key) < 0) {
            current = current->forward[i];
        }
        update[i] = current;
    }

    // 检查是否已存在该键
    current = current->forward[0];
    if (current && strcmp(current->key, key) == 0) {
        return 1;  // 键已存在
    }

    // 生成新节点层数
    int new_level = _random_level(sl);

    // 如果新节点层数超过当前最高层，更新最高层
    if (new_level > sl->level) {
        for (int i = sl->level; i < new_level; i++) {
            update[i] = sl->header;
        }
        sl->level = new_level;
    }

    // 创建新节点
    skiptable_node_t *new_node = _create_node(key, value, new_level);
    if (!new_node) return -2;  // 内存分配失败

    // 插入新节点到各层
    for (int i = 0; i < new_level; i++) {
        new_node->forward[i] = update[i]->forward[i];
        update[i]->forward[i] = new_node;
    }

    sl->count++;
    return 0;
}

// 获取键对应的值
char* kvs_skiptable_get(kvs_skiptable_t *sl, const char *key) {
    if (!sl || !key) return NULL;

    skiptable_node_t *current = sl->header;

    // 从最高层开始查找
    for (int i = sl->level - 1; i >= 0; i--) {
        while (current->forward[i] && strcmp(current->forward[i]->key, key) < 0) {
            current = current->forward[i];
        }
    }

    // 检查目标节点
    current = current->forward[0];
    if (current && strcmp(current->key, key) == 0) {
        return current->value;
    }

    return NULL;  // 键不存在
}

// 修改键对应的值
int kvs_skiptable_mod(kvs_skiptable_t *sl, const char *key, const char *value) {
    if (!sl || !key || !value) return -1;

    skiptable_node_t *current = sl->header;

    // 查找目标节点
    for (int i = sl->level - 1; i >= 0; i--) {
        while (current->forward[i] && strcmp(current->forward[i]->key, key) < 0) {
            current = current->forward[i];
        }
    }

    current = current->forward[0];
    if (!current || strcmp(current->key, key) != 0) {
        return 1;  // 键不存在
    }

    // 先分配并拷贝新值，失败时不破坏旧值
    size_t vlen = strlen(value);
    char *nv = (char *)kvs_malloc(vlen + 1);
    if (!nv) return -2;  // 内存分配失败
    memcpy(nv, value, vlen + 1);

    kvs_free(current->value);
    current->value = nv;
    return 0;
}

// 删除键值对
int kvs_skiptable_del(kvs_skiptable_t *sl, const char *key) {
    if (!sl || !key) return -1;

    skiptable_node_t *update[32];
    skiptable_node_t *current = sl->header;

    // 查找目标节点并记录更新位置
    for (int i = sl->level - 1; i >= 0; i--) {
        while (current->forward[i] && strcmp(current->forward[i]->key, key) < 0) {
            current = current->forward[i];
        }
        update[i] = current;
    }

    current = current->forward[0];
    if (!current || strcmp(current->key, key) != 0) {
        return 1;  // 键不存在
    }

    // 从各层移除节点
    for (int i = 0; i < sl->level; i++) {
        if (update[i]->forward[i] != current) {
            break;
        }
        update[i]->forward[i] = current->forward[i];
    }

    // 更新跳表最高层
    while (sl->level > 1 && sl->header->forward[sl->level - 1] == NULL) {
        sl->level--;
    }

    // 释放节点内存
    kvs_free(current->key);
    kvs_free(current->value);
    kvs_free(current->forward);
    kvs_free(current);

    sl->count--;
    return 0;
}
// 检查键是否存在
int kvs_skiptable_exist(kvs_skiptable_t *sl, const char *key) {
    if (!sl || !key) return -1;  // 参数错误
    
    // 调用get函数判断键是否存在
    char *value = kvs_skiptable_get(sl, key);
    if (value != NULL) {
        return 0;  // 键存在
    } else {
        return 1;  // 键不存在
    }
}
