/*
 * hiredis 兼容性测试
 * 安装：sudo apt install -y libhiredis-dev
 * 编译：gcc -o hiredis_test hiredis_test.c -lhiredis
 * 运行：./hiredis_test <ip> <port>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <hiredis/hiredis.h>

static int g_fail = 0;
#define CHECK(cond, name) do { if (cond) printf("  PASS  %s\n", name); else { printf("  FAIL  %s\n", name); g_fail++; } } while (0)

int main(int argc, char *argv[]) {
    if (argc != 3) {
        printf("usage: %s <ip> <port>\n", argv[0]);
        return -1;
    }
    redisContext *c = redisConnect(argv[1], atoi(argv[2]));
    if (!c || c->err) {
        printf("connect failed: %s\n", c ? c->errstr : "alloc error");
        return -1;
    }
    redisReply *r;

    r = redisCommand(c, "PING");
    CHECK(r && r->type == REDIS_REPLY_STATUS && strcmp(r->str, "PONG") == 0, "PING -> PONG");
    freeReplyObject(r);

    r = redisCommand(c, "SET %s %s", "hi_key", "hello hiredis");
    CHECK(r && r->type == REDIS_REPLY_STATUS && strcmp(r->str, "OK") == 0, "SET -> OK");
    freeReplyObject(r);

    r = redisCommand(c, "GET %s", "hi_key");
    CHECK(r && r->type == REDIS_REPLY_STRING && strcmp(r->str, "hello hiredis") == 0, "GET -> 字符串");
    freeReplyObject(r);

    r = redisCommand(c, "EXIST %s", "hi_key");
    CHECK(r && r->type == REDIS_REPLY_INTEGER && r->integer == 1, "EXIST -> 整数 1");
    freeReplyObject(r);

    r = redisCommand(c, "DEL %s", "hi_key");
    CHECK(r && r->type == REDIS_REPLY_INTEGER && r->integer == 1, "DEL -> 整数 1");
    freeReplyObject(r);

    r = redisCommand(c, "GET %s", "hi_key");
    CHECK(r && r->type == REDIS_REPLY_NIL, "GET 不存在 -> nil");
    freeReplyObject(r);

    // %b 表示二进制安全参数（指针 + 长度），用来发 5MB 大 value
    size_t n = 5 * 1024 * 1024;
    char *big = malloc(n);
    for (size_t i = 0; i < n; i++) big[i] = 'a' + i % 26;
    r = redisCommand(c, "HSET %s %b", "hi_big", big, n);
    CHECK(r && r->type == REDIS_REPLY_STATUS, "HSET 5MB 大 value");
    freeReplyObject(r);
    r = redisCommand(c, "HGET %s", "hi_big");
    CHECK(r && r->type == REDIS_REPLY_STRING && r->len == n && memcmp(r->str, big, n) == 0, "HGET 5MB 大 value 内容一致");
    freeReplyObject(r);
    free(big);

    // pipeline：先把 100 条命令都放进发送缓冲区，再依次取回复
    for (int i = 0; i < 100; i++) redisAppendCommand(c, "RSET hi_k%d v%d", i, i);
    int ok = 0;
    for (int i = 0; i < 100; i++) {
        if (redisGetReply(c, (void **)&r) == REDIS_OK) {
            ok += (r->type == REDIS_REPLY_STATUS && strcmp(r->str, "OK") == 0);
            freeReplyObject(r);
        }
    }
    CHECK(ok == 100, "pipeline 100 条 RSET");

    r = redisCommand(c, "FOO");
    CHECK(r && r->type == REDIS_REPLY_ERROR, "未知命令 -> 错误回复");
    freeReplyObject(r);

    redisFree(c);
    printf("\n%s：失败 %d 项\n", g_fail ? "有失败" : "全部通过", g_fail);
    return g_fail ? 1 : 0;
}
