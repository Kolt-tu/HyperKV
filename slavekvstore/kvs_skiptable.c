#include "kvstore.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>



// 生成随机层数
static int _random_level(kvs_skiptable_t *sl) {
    int level = 1;
    while ((rand() % 100) < sl->p * 100 && level < sl->max_level) {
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
    sl->max_level = 16;  // 固定最大层数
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

    srand((unsigned int)time(NULL));
    return 0;
}

// 销毁跳表
void kvs_skiptable_destroy(kvs_skiptable_t *sl) {
    if (!sl) return;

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
    if (!sl || !key || !value) return -1;
    char *str = kvs_skiptable_get(sl,key);
     if(str != NULL) return 1;
    skiptable_node_t *update[sl->max_level];  // 记录各层需要更新的节点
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

    // 释放旧值并分配新值
    kvs_free(current->value);
    current->value = (char *)kvs_malloc(strlen(value) + 1);
    if (!current->value) return -2;  // 内存分配失败

    strcpy(current->value, value);
    return 0;
}

// 删除键值对
int kvs_skiptable_del(kvs_skiptable_t *sl, const char *key) {
    if (!sl || !key) return -1;

    skiptable_node_t *update[sl->max_level];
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