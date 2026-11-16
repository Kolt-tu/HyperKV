/*
 * kvstore 测试与功能演示套件 (Testcase.c)
 * 编译：make Testcase  或  gcc -O2 -Wall -o Testcase tests/Testcase.c -lpthread
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/time.h>
#include <ctype.h>
#include <stdint.h>

#define TIME_SUB_MS(tv1, tv2) ((long long)((tv1).tv_sec - (tv2).tv_sec) * 1000LL + ((tv1).tv_usec - (tv2).tv_usec) / 1000LL)
#define TIME_SUB_US(tv1, tv2) ((long long)((tv1).tv_sec - (tv2).tv_sec) * 1000000LL + ((tv1).tv_usec - (tv2).tv_usec))

static int g_fail = 0;
static int g_pipe_window = 1;
static int g_threads = 50;
static char g_target_ip[64] = {0};
static unsigned short g_target_port = 0;

/* ---------------- 统一测试指标精简打印 ---------------- */

static void print_metrics(const char *case_name, long long cmd_count, long long elapsed_us, int pass, const char *detail) {
    double elapsed_ms = (double)elapsed_us / 1000.0;
    if (elapsed_ms < 0.001) elapsed_ms = 0.001;
    long long qps = (long long)((double)cmd_count * 1000000.0 / (double)(elapsed_us > 0 ? elapsed_us : 1));
    printf("  [%s] %-26s | 数量: %6lld | 耗时: %7.1f ms | QPS: %7lld | %s\n",
           pass ? "PASS" : "FAIL", case_name, cmd_count, elapsed_ms, qps, detail ? detail : "OK");
    if (!pass) g_fail++;
}

/* ---------------- 网络收发与 RESP 解析 ---------------- */

typedef struct {
    int    fd;
    char  *rbuf;
    size_t rpos;
    size_t rlen;
    size_t rcap;
} kvs_cli_t;

static kvs_cli_t *cli_connect(const char *ip, unsigned short port) {
    struct sockaddr_in server_addr;
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = inet_addr(ip);
    server_addr.sin_port = htons(port);

    int fd = -1;
    for (int retry = 0; retry < 100; retry++) {
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) { perror("socket"); exit(1); }
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        if (connect(fd, (struct sockaddr *)&server_addr, sizeof(server_addr)) == 0) break;
        close(fd);
        fd = -1;
        usleep(50000);
    }
    if (fd < 0) {
        perror("connect");
        exit(1);
    }

    kvs_cli_t *c = (kvs_cli_t *)calloc(1, sizeof(kvs_cli_t));
    c->fd = fd;
    c->rcap = 256 * 1024;
    c->rbuf = (char *)malloc(c->rcap);
    return c;
}

static void cli_close(kvs_cli_t *c) {
    if (!c) return;
    close(c->fd);
    free(c->rbuf);
    free(c);
}

static void send_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n <= 0) { perror("send"); exit(1); }
        off += (size_t)n;
    }
}

static void cli_fill(kvs_cli_t *c) {
    if (c->rpos > 0) {
        if (c->rpos < c->rlen) {
            memmove(c->rbuf, c->rbuf + c->rpos, c->rlen - c->rpos);
            c->rlen -= c->rpos;
        } else {
            c->rlen = 0;
        }
        c->rpos = 0;
    }
    if (c->rcap - c->rlen < 65536) {
        c->rcap *= 2;
        c->rbuf = (char *)realloc(c->rbuf, c->rcap);
    }
    ssize_t n = recv(c->fd, c->rbuf + c->rlen, c->rcap - c->rlen, 0);
    if (n <= 0) { perror("recv"); exit(1); }
    c->rlen += (size_t)n;
}

static int cli_read_line(kvs_cli_t *c, char *out, size_t max) {
    while (1) {
        for (size_t i = c->rpos; i + 1 < c->rlen; i++) {
            if (c->rbuf[i] == '\r' && c->rbuf[i + 1] == '\n') {
                size_t linelen = (i + 2) - c->rpos;
                size_t copy = (linelen < max - 1) ? linelen : (max - 1);
                memcpy(out, c->rbuf + c->rpos, copy);
                out[copy] = '\0';
                c->rpos = i + 2;
                return (int)copy;
            }
        }
        cli_fill(c);
    }
}

static void cli_read_exact(kvs_cli_t *c, char *out, size_t len) {
    size_t copied = 0;
    while (copied < len) {
        size_t avail = c->rlen - c->rpos;
        if (avail > 0) {
            size_t take = (len - copied < avail) ? (len - copied) : avail;
            memcpy(out + copied, c->rbuf + c->rpos, take);
            c->rpos += take;
            copied += take;
        } else {
            cli_fill(c);
        }
    }
}

static char *cli_recv_reply(kvs_cli_t *c, long *out_len) {
    char line[256];
    cli_read_line(c, line, sizeof(line));
    if (line[0] == '$') {
        long len = atol(line + 1);
        if (len < 0) {
            if (out_len) *out_len = -1;
            return NULL;
        }
        char *data = (char *)malloc((size_t)len + 2);
        cli_read_exact(c, data, (size_t)len + 2);
        data[len] = '\0';
        if (out_len) *out_len = len;
        return data;
    }
    if (out_len) *out_len = (long)strlen(line);
    return strdup(line);
}

static char *build_cmd(int argc, const char **argv, const size_t *argl, size_t *out_len) {
    size_t total = 32;
    for (int i = 0; i < argc; i++) total += argl[i] + 32;
    char *buf = (char *)malloc(total);
    size_t pos = (size_t)sprintf(buf, "*%d\r\n", argc);
    for (int i = 0; i < argc; i++) {
        pos += (size_t)sprintf(buf + pos, "$%zu\r\n", argl[i]);
        memcpy(buf + pos, argv[i], argl[i]);
        pos += argl[i];
        buf[pos++] = '\r';
        buf[pos++] = '\n';
    }
    *out_len = pos;
    return buf;
}

static void cli_send_cmd(kvs_cli_t *c, int argc, const char **argv) {
    size_t argl_stack[64];
    size_t *argl = (argc <= 64) ? argl_stack : (size_t *)malloc(sizeof(size_t) * argc);
    for (int i = 0; i < argc; i++) argl[i] = strlen(argv[i]);
    size_t len;
    char *buf = build_cmd(argc, argv, argl, &len);
    send_all(c->fd, buf, len);
    free(buf);
    if (argl != argl_stack) free(argl);
}

static long long cli_get_dbsize(kvs_cli_t *c) {
    cli_send_cmd(c, 1, (const char *[]){ "DBSIZE" });
    long rlen = 0;
    char *r = cli_recv_reply(c, &rlen);
    long long cnt = (r && r[0] == ':') ? atoll(r + 1) : 0;
    free(r);
    return cnt;
}

/* ---------------- 多线程并发 1-by-1 压测辅助 ---------------- */

typedef enum {
    WORK_WRITE = 0,
    WORK_VERIFY = 1,
    WORK_ECHO = 2
} work_kind_t;

typedef struct {
    work_kind_t       kind;
    kvs_cli_t        *cli;
    pthread_barrier_t *barrier;
    const char       *cmd_op;
    const char       *key_prefix;
    const char       *val_prefix;
    const char       *expect_status;
    int               start_idx;
    int               count;
    int               ok_cnt;
} mt_worker_arg_t;

static void *mt_worker_fn(void *arg) {
    mt_worker_arg_t *w = (mt_worker_arg_t *)arg;
    char req[256], line[256], k[64], v[64], expect_v[64];
    int ok = 0;

    pthread_barrier_wait(w->barrier);

    if (w->kind == WORK_ECHO) {
        for (int i = 0; i < w->count; i++) {
            send_all(w->cli->fd, "*2\r\n$4\r\nECHO\r\n$5\r\nhello\r\n", 25);
            long rlen = 0;
            char *r = cli_recv_reply(w->cli, &rlen);
            if (r && rlen == 5 && memcmp(r, "hello", 5) == 0) ok++;
            free(r);
        }
    } else if (w->kind == WORK_WRITE) {
        size_t cmd_len = strlen(w->cmd_op);
        for (int i = 0; i < w->count; i++) {
            int idx = w->start_idx + i;
            int kl = snprintf(k, sizeof(k), "%s_%06d", w->key_prefix, idx);
            int n;
            if (w->val_prefix) {
                int vl = snprintf(v, sizeof(v), "%s_%06d", w->val_prefix, idx);
                n = snprintf(req, sizeof(req),
                             "*3\r\n$%zu\r\n%s\r\n$%d\r\n%s\r\n$%d\r\n%s\r\n",
                             cmd_len, w->cmd_op, kl, k, vl, v);
            } else {
                n = snprintf(req, sizeof(req),
                             "*2\r\n$%zu\r\n%s\r\n$%d\r\n%s\r\n",
                             cmd_len, w->cmd_op, kl, k);
            }
            send_all(w->cli->fd, req, (size_t)n);
            cli_read_line(w->cli, line, sizeof(line));
            if (strcmp(line, w->expect_status) == 0) ok++;
        }
    } else {
        size_t cmd_len = strlen(w->cmd_op);
        for (int i = 0; i < w->count; i++) {
            int idx = w->start_idx + i;
            int kl = snprintf(k, sizeof(k), "%s_%06d", w->key_prefix, idx);
            int n = snprintf(req, sizeof(req),
                             "*2\r\n$%zu\r\n%s\r\n$%d\r\n%s\r\n",
                             cmd_len, w->cmd_op, kl, k);
            send_all(w->cli->fd, req, (size_t)n);
            long rlen = 0;
            char *r = cli_recv_reply(w->cli, &rlen);
            if (w->val_prefix == NULL) {
                if (r == NULL) ok++;
            } else {
                snprintf(expect_v, sizeof(expect_v), "%s_%06d", w->val_prefix, idx);
                if (r && strcmp(r, expect_v) == 0) ok++;
            }
            free(r);
        }
    }

    w->ok_cnt = ok;
    return NULL;
}

static int run_mt_seq(work_kind_t kind, const char *cmd_op, const char *key_prefix,
                      const char *val_prefix, int start_idx, int count,
                      const char *expect_status, long long *out_us) {
    int nth = (count < g_threads) ? count : g_threads;
    if (nth < 1) nth = 1;
    pthread_t *tids = (pthread_t *)calloc((size_t)nth, sizeof(pthread_t));
    mt_worker_arg_t *args = (mt_worker_arg_t *)calloc((size_t)nth, sizeof(mt_worker_arg_t));
    pthread_barrier_t barrier;
    pthread_barrier_init(&barrier, NULL, (unsigned int)(nth + 1));

    int base = count / nth;
    int rem = count % nth;
    int cur = start_idx;
    for (int t = 0; t < nth; t++) {
        int cnt = base + (t < rem ? 1 : 0);
        args[t].kind = kind;
        args[t].cli = cli_connect(g_target_ip, g_target_port);
        args[t].barrier = &barrier;
        args[t].cmd_op = cmd_op;
        args[t].key_prefix = key_prefix;
        args[t].val_prefix = val_prefix;
        args[t].expect_status = expect_status;
        args[t].start_idx = cur;
        args[t].count = cnt;
        cur += cnt;
        pthread_create(&tids[t], NULL, mt_worker_fn, &args[t]);
    }

    pthread_barrier_wait(&barrier);
    struct timeval t0, t1;
    gettimeofday(&t0, NULL);

    int total_ok = 0;
    for (int t = 0; t < nth; t++) {
        pthread_join(tids[t], NULL);
        total_ok += args[t].ok_cnt;
        cli_close(args[t].cli);
    }
    gettimeofday(&t1, NULL);
    pthread_barrier_destroy(&barrier);
    free(tids);
    free(args);
    *out_us = TIME_SUB_US(t1, t0);
    return total_ok;
}

/* ---------------- 核心高效批量读写与校验 ---------------- */

static int run_bulk_write_op(kvs_cli_t *c, const char *case_title, const char *cmd_op,
                             const char *key_prefix, const char *val_prefix,
                             int start_idx, int count, const char *expect_status) {
    int win = g_pipe_window > 0 ? g_pipe_window : 1;
    if (win == 1 && g_threads > 1 && count >= 100 && g_target_port > 0) {
        long long us = 0;
        int ok_cnt = run_mt_seq(WORK_WRITE, cmd_op, key_prefix, val_prefix, start_idx, count, expect_status, &us);
        char detail[128];
        snprintf(detail, sizeof(detail), "成功: %d/%d", ok_cnt, count);
        print_metrics(case_title, count, us, ok_cnt == count, detail);
        return (ok_cnt == count) ? 0 : -1;
    }
    size_t sbuf_cap = (size_t)win * 128 + 1024;
    char *sbuf = (char *)malloc(sbuf_cap);
    char line[256];
    int ok_cnt = 0;

    struct timeval t0, t1;
    gettimeofday(&t0, NULL);

    int i = 0;
    while (i < count) {
        int batch = (count - i < win) ? (count - i) : win;
        size_t pos = 0;
        for (int b = 0; b < batch; b++) {
            int idx = start_idx + i + b;
            char k[64], v[64];
            int kl = snprintf(k, sizeof(k), "%s_%06d", key_prefix, idx);
            if (val_prefix) {
                int vl = snprintf(v, sizeof(v), "%s_%06d", val_prefix, idx);
                pos += (size_t)snprintf(sbuf + pos, sbuf_cap - pos,
                                        "*3\r\n$%zu\r\n%s\r\n$%d\r\n%s\r\n$%d\r\n%s\r\n",
                                        strlen(cmd_op), cmd_op, kl, k, vl, v);
            } else {
                pos += (size_t)snprintf(sbuf + pos, sbuf_cap - pos,
                                        "*2\r\n$%zu\r\n%s\r\n$%d\r\n%s\r\n",
                                        strlen(cmd_op), cmd_op, kl, k);
            }
        }
        send_all(c->fd, sbuf, pos);

        for (int b = 0; b < batch; b++) {
            cli_read_line(c, line, sizeof(line));
            if (strcmp(line, expect_status) == 0) ok_cnt++;
        }
        i += batch;
    }

    gettimeofday(&t1, NULL);
    free(sbuf);

    char detail[128];
    snprintf(detail, sizeof(detail), "成功: %d/%d", ok_cnt, count);
    print_metrics(case_title, count, TIME_SUB_US(t1, t0), ok_cnt == count, detail);
    return (ok_cnt == count) ? 0 : -1;
}

static int run_bulk_get_verify(kvs_cli_t *c, const char *case_title, const char *get_op,
                               const char *key_prefix, const char *val_prefix,
                               int start_idx, int count) {
    int win = g_pipe_window > 0 ? g_pipe_window : 1;
    if (win == 1 && g_threads > 1 && count >= 100 && g_target_port > 0) {
        long long us = 0;
        int match_cnt = run_mt_seq(WORK_VERIFY, get_op, key_prefix, val_prefix, start_idx, count, NULL, &us);
        char detail[128];
        double pct = count > 0 ? (double)match_cnt * 100.0 / (double)count : 0.0;
        snprintf(detail, sizeof(detail), "数据一致: %d/%d (%.1f%%)", match_cnt, count, pct);
        print_metrics(case_title, count, us, match_cnt == count, detail);
        return (match_cnt == count) ? 0 : -1;
    }
    size_t sbuf_cap = (size_t)win * 128 + 1024;
    char *sbuf = (char *)malloc(sbuf_cap);
    int match_cnt = 0;

    struct timeval t0, t1;
    gettimeofday(&t0, NULL);

    int i = 0;
    while (i < count) {
        int batch = (count - i < win) ? (count - i) : win;
        size_t pos = 0;
        for (int b = 0; b < batch; b++) {
            int idx = start_idx + i + b;
            char k[64];
            int kl = snprintf(k, sizeof(k), "%s_%06d", key_prefix, idx);
            pos += (size_t)snprintf(sbuf + pos, sbuf_cap - pos,
                                    "*2\r\n$%zu\r\n%s\r\n$%d\r\n%s\r\n",
                                    strlen(get_op), get_op, kl, k);
        }
        send_all(c->fd, sbuf, pos);

        for (int b = 0; b < batch; b++) {
            int idx = start_idx + i + b;
            long rlen = 0;
            char *r = cli_recv_reply(c, &rlen);
            if (val_prefix == NULL) {
                if (r == NULL) match_cnt++;
            } else {
                char expect_v[64];
                snprintf(expect_v, sizeof(expect_v), "%s_%06d", val_prefix, idx);
                if (r && strcmp(r, expect_v) == 0) match_cnt++;
            }
            free(r);
        }
        i += batch;
    }

    gettimeofday(&t1, NULL);
    free(sbuf);

    char detail[128];
    double pct = count > 0 ? (double)match_cnt * 100.0 / (double)count : 0.0;
    snprintf(detail, sizeof(detail), "数据一致: %d/%d (%.1f%%)", match_cnt, count, pct);
    print_metrics(case_title, count, TIME_SUB_US(t1, t0), match_cnt == count, detail);
    return (match_cnt == count) ? 0 : -1;
}

/* ---------------- 统一 10w 测试 (全量/增量/主从通用，支持智能顺延) ---------------- */

static void unified_test_write(kvs_cli_t *c, int count, int start_idx, int auto_append) {
    if (count <= 0) count = 100000;
    if (auto_append && start_idx == 0) {
        long long curr = cli_get_dbsize(c);
        if (curr > 0) {
            start_idx = (int)curr;
        }
    }
    char title[64];
    snprintf(title, sizeof(title), "批量写入 (起始: %d)", start_idx);
    run_bulk_write_op(c, title, "SET", "kvs_10w_key", "kvs_10w_val", start_idx, count, "+OK\r\n");
}

static void unified_test_verify(kvs_cli_t *c, int count, int start_idx) {
    if (count <= 0) count = 100000;
    for (int wait_i = 0; wait_i < 50; wait_i++) {
        long long cnt = cli_get_dbsize(c);
        if (cnt >= (start_idx + count)) break;
        usleep(100000);
    }
    char title[64];
    snprintf(title, sizeof(title), "读取校验 (起始: %d)", start_idx);
    run_bulk_get_verify(c, title, "GET", "kvs_10w_key", "kvs_10w_val", start_idx, count);
}

/* ---------------- 存储引擎万级独立功能测试 (SET/GET/MOD/EXIST/DEL) ---------------- */

static void engine_functional_suite(kvs_cli_t *c, const char *eng_name, const char *prefix, int count) {
    char c_set[16], c_get[16], c_mod[16], c_exist[16], c_del[16];
    char kpre[32], title[64];

    snprintf(c_set,   sizeof(c_set),   "%sSET",   prefix);
    snprintf(c_get,   sizeof(c_get),   "%sGET",   prefix);
    snprintf(c_mod,   sizeof(c_mod),   "%sMOD",   prefix);
    snprintf(c_exist, sizeof(c_exist), "%sEXIST", prefix);
    snprintf(c_del,   sizeof(c_del),   "%sDEL",   prefix);
    snprintf(kpre,    sizeof(kpre),    "%s_key",  eng_name);

    printf("\n--- 引擎独立功能测试: [%s] (规模: %d 条) ---\n", eng_name, count);

    snprintf(title, sizeof(title), "%s 插入", c_set);
    run_bulk_write_op(c, title, c_set, kpre, "val_init", 0, count, "+OK\r\n");

    snprintf(title, sizeof(title), "%s 获取校验", c_get);
    run_bulk_get_verify(c, title, c_get, kpre, "val_init", 0, count);

    snprintf(title, sizeof(title), "%s 修改", c_mod);
    run_bulk_write_op(c, title, c_mod, kpre, "val_modified", 0, count, "+OK\r\n");

    snprintf(title, sizeof(title), "%s 校验修改后", c_get);
    run_bulk_get_verify(c, title, c_get, kpre, "val_modified", 0, count);

    snprintf(title, sizeof(title), "%s 存在性检查", c_exist);
    run_bulk_write_op(c, title, c_exist, kpre, NULL, 0, count, ":1\r\n");

    snprintf(title, sizeof(title), "%s 删除", c_del);
    run_bulk_write_op(c, title, c_del, kpre, NULL, 0, count, ":1\r\n");

    snprintf(title, sizeof(title), "%s 校验删除后不存在", c_exist);
    run_bulk_write_op(c, title, c_exist, kpre, NULL, 0, count, ":0\r\n");
}

/* ---------------- 批量处理测试 (Pipeline + MSET/MGET) ---------------- */

static void batch_processing_suite(kvs_cli_t *c, int total_keys) {
    printf("\n--- 批量处理测试 (Pipeline 批量 + 原生 MSET/MGET, 规模: %d 条) ---\n", total_keys);

    int saved_win = g_pipe_window;
    g_pipe_window = 128;
    run_bulk_write_op(c, "Pipeline 批量 HSET (128/批)", "HSET", "pipe_batch", "pipe_val", 0, total_keys, "+OK\r\n");
    run_bulk_get_verify(c, "Pipeline 批量 HGET (128/批)", "HGET", "pipe_batch", "pipe_val", 0, total_keys);
    run_bulk_write_op(c, "Pipeline 批量 HDEL 清理", "HDEL", "pipe_batch", NULL, 0, total_keys, ":1\r\n");
    g_pipe_window = saved_win;

    const char *mset_cmds[] = { "MSET", "RMSET", "HMSET", "SMSET" };
    const char *mget_cmds[] = { "MGET", "RMGET", "HMGET", "SMGET" };
    const char *del_cmds[]  = { "DEL",  "RDEL",  "HDEL",  "SDEL"  };
    const char *eng_names[] = { "array", "rbtree", "hash", "skiptable" };

    int keys_per_cmd = 100;
    int num_cmds = total_keys / keys_per_cmd;
    if (num_cmds < 1) num_cmds = 1;
    int actual_keys = num_cmds * keys_per_cmd;

    for (int e = 0; e < 4; e++) {
        struct timeval t0, t1;
        gettimeofday(&t0, NULL);

        int mset_ok = 0;
        const char **argv = (const char **)malloc(sizeof(char *) * (1 + keys_per_cmd * 2));
        char (*kpool)[48] = malloc(sizeof(*kpool) * keys_per_cmd);
        char (*vpool)[48] = malloc(sizeof(*vpool) * keys_per_cmd);

        for (int cmd_i = 0; cmd_i < num_cmds; cmd_i++) {
            argv[0] = mset_cmds[e];
            for (int j = 0; j < keys_per_cmd; j++) {
                int idx = cmd_i * keys_per_cmd + j;
                snprintf(kpool[j], 48, "mset_%s_%06d", eng_names[e], idx);
                snprintf(vpool[j], 48, "mval_%s_%06d", eng_names[e], idx);
                argv[1 + j * 2]     = kpool[j];
                argv[1 + j * 2 + 1] = vpool[j];
            }
            cli_send_cmd(c, 1 + keys_per_cmd * 2, argv);

            char line[128];
            cli_read_line(c, line, sizeof(line));
            if (strcmp(line, "+OK\r\n") == 0) mset_ok++;
        }
        gettimeofday(&t1, NULL);

        char title[64], detail[64];
        snprintf(title, sizeof(title), "%s 原生批量写入", mset_cmds[e]);
        snprintf(detail, sizeof(detail), "成功: %d/%d (100条/命令)", mset_ok, num_cmds);
        print_metrics(title, num_cmds, TIME_SUB_US(t1, t0), mset_ok == num_cmds, detail);

        gettimeofday(&t0, NULL);
        int mget_match = 0;
        for (int cmd_i = 0; cmd_i < num_cmds; cmd_i++) {
            argv[0] = mget_cmds[e];
            for (int j = 0; j < keys_per_cmd; j++) {
                int idx = cmd_i * keys_per_cmd + j;
                snprintf(kpool[j], 48, "mset_%s_%06d", eng_names[e], idx);
                argv[1 + j] = kpool[j];
            }
            cli_send_cmd(c, 1 + keys_per_cmd, argv);

            char line[128];
            cli_read_line(c, line, sizeof(line));
            int arr_len = (line[0] == '*') ? atoi(line + 1) : -1;
            if (arr_len == keys_per_cmd) {
                for (int j = 0; j < keys_per_cmd; j++) {
                    int idx = cmd_i * keys_per_cmd + j;
                    snprintf(vpool[j], 48, "mval_%s_%06d", eng_names[e], idx);
                    long rlen = 0;
                    char *val = cli_recv_reply(c, &rlen);
                    if (val && strcmp(val, vpool[j]) == 0) mget_match++;
                    free(val);
                }
            }
        }
        gettimeofday(&t1, NULL);

        snprintf(title, sizeof(title), "%s 原生批量获取", mget_cmds[e]);
        snprintf(detail, sizeof(detail), "一致: %d/%d", mget_match, actual_keys);
        print_metrics(title, num_cmds, TIME_SUB_US(t1, t0), mget_match == actual_keys, detail);

        char pre[64];
        snprintf(pre, sizeof(pre), "mset_%s", eng_names[e]);
        int win_bak = g_pipe_window;
        g_pipe_window = 128;
        char del_title[64];
        snprintf(del_title, sizeof(del_title), "%s 清理数据", del_cmds[e]);
        run_bulk_write_op(c, del_title, del_cmds[e], pre, NULL, 0, actual_keys, ":1\r\n");
        g_pipe_window = win_bak;

        free(argv);
        free(kpool);
        free(vpool);
    }
}

/* ---------------- 内存管理三态测量 (系统内存 / 内存池 / jemalloc) ---------------- */

static void parse_info_val(const char *info, const char *key, char *out, size_t out_sz) {
    out[0] = '\0';
    if (!info) return;
    char pat[128];
    snprintf(pat, sizeof(pat), "%s:", key);
    const char *p = strstr(info, pat);
    if (!p) return;
    p += strlen(pat);
    size_t i = 0;
    while (p[i] && p[i] != '\r' && p[i] != '\n' && i < out_sz - 1) {
        out[i] = p[i];
        i++;
    }
    out[i] = '\0';
}

static void demo_memory_for_engine(kvs_cli_t *c, const char *eng_name, const char *set_cmd, int count) {
    const char *allocs[] = { "system", "mempool", "jemalloc" };
    const char *labels[] = { "系统内存 (glibc)", "内存池 (mempool)", "jemalloc" };

    printf("\n--- 内存三态对比 [%s] (system / mempool / jemalloc, 负载: %d 条) ---\n", eng_name, count);

    typedef struct {
        long start_vm, start_rss;
        long peak_vm,  peak_rss;
        long end_vm,   end_rss;
    } mem_row_t;
    mem_row_t rows[3];
    memset(rows, 0, sizeof(rows));

    const int exec_order[3] = { 1, 2, 0 }; /* 先 mempool/jemalloc 后 system，避免 glibc tcache 残留干扰 Start VM */
    for (int idx = 0; idx < 3; idx++) {
        int m = exec_order[idx];
        long rlen = 0;
        char *r = NULL;

        cli_send_cmd(c, 3, (const char *[]){ "MEMSTAT", "ALLOCATOR", allocs[m] });
        r = cli_recv_reply(c, &rlen); free(r);

        cli_send_cmd(c, 2, (const char *[]){ "MEMSTAT", "START" });
        r = cli_recv_reply(c, &rlen); free(r);

        char title[64];
        snprintf(title, sizeof(title), "[%s/%s] 插入数据", eng_name, allocs[m]);
        run_bulk_write_op(c, title, set_cmd, "mem_key", "mem_val_data", 0, count, "+OK\r\n");

        cli_send_cmd(c, 2, (const char *[]){ "MEMSTAT", "PEAK" });
        r = cli_recv_reply(c, &rlen); free(r);

        cli_send_cmd(c, 1, (const char *[]){ "FLUSHALL" });
        r = cli_recv_reply(c, &rlen); free(r);

        cli_send_cmd(c, 2, (const char *[]){ "MEMSTAT", "END" });
        r = cli_recv_reply(c, &rlen); free(r);

        cli_send_cmd(c, 1, (const char *[]){ "MEMSTAT" });
        char *minfo = cli_recv_reply(c, &rlen);
        char val[64];
        parse_info_val(minfo, "start_virtual_kb",  val, sizeof(val)); rows[m].start_vm  = atol(val);
        parse_info_val(minfo, "start_physical_kb", val, sizeof(val)); rows[m].start_rss = atol(val);
        parse_info_val(minfo, "peak_virtual_kb",   val, sizeof(val)); rows[m].peak_vm   = atol(val);
        parse_info_val(minfo, "peak_physical_kb",  val, sizeof(val)); rows[m].peak_rss  = atol(val);
        parse_info_val(minfo, "end_virtual_kb",    val, sizeof(val)); rows[m].end_vm    = atol(val);
        parse_info_val(minfo, "end_physical_kb",   val, sizeof(val)); rows[m].end_rss   = atol(val);
        free(minfo);
    }

    printf("\n[%s] %-12s | %-12s | %-16s | %-16s | %-16s\n", eng_name, "分配器方式", "指标类型", "开始状态 (KB)", "峰值状态 (KB)", "结束状态 (KB)");
    printf("-------------------+--------------+------------------+------------------+------------------\n");
    for (int m = 0; m < 3; m++) {
        printf("%-18s | 物理内存(RSS) | %16ld | %16ld | %16ld\n", labels[m], rows[m].start_rss, rows[m].peak_rss, rows[m].end_rss);
        printf("%-18s | 虚拟内存(VM)  | %16ld | %16ld | %16ld\n", "", rows[m].start_vm, rows[m].peak_vm, rows[m].end_vm);
        printf("-------------------+--------------+------------------+------------------+------------------\n");
    }
}

static void demo_memory_three_allocators(kvs_cli_t *c, int count) {
    int saved_win = g_pipe_window;
    if (saved_win < 64) g_pipe_window = 64;
    demo_memory_for_engine(c, "rbtree", "RSET", count);
    demo_memory_for_engine(c, "hash",   "HSET", count);
    g_pipe_window = saved_win;
}

static void run_echo_bench(kvs_cli_t *c, int count) {
    if (count <= 0) count = 10000;
    int win = g_pipe_window > 0 ? g_pipe_window : 1;
    if (win == 1 && g_threads > 1 && count >= 100 && g_target_port > 0) {
        long long us = 0;
        int ok_cnt = run_mt_seq(WORK_ECHO, "ECHO", NULL, NULL, 0, count, NULL, &us);
        char detail[64];
        snprintf(detail, sizeof(detail), "成功: %d/%d", ok_cnt, count);
        print_metrics("ECHO 基准测试", count, us, ok_cnt == count, detail);
        return;
    }
    size_t sbuf_cap = (size_t)win * 64 + 256;
    char *sbuf = (char *)malloc(sbuf_cap);
    int ok_cnt = 0;

    struct timeval t0, t1;
    gettimeofday(&t0, NULL);

    int i = 0;
    while (i < count) {
        int batch = (count - i < win) ? (count - i) : win;
        size_t pos = 0;
        for (int b = 0; b < batch; b++) {
            memcpy(sbuf + pos, "*2\r\n$4\r\nECHO\r\n$5\r\nhello\r\n", 25);
            pos += 25;
        }
        send_all(c->fd, sbuf, pos);
        for (int b = 0; b < batch; b++) {
            long rlen = 0;
            char *r = cli_recv_reply(c, &rlen);
            if (r && rlen == 5 && memcmp(r, "hello", 5) == 0) ok_cnt++;
            free(r);
        }
        i += batch;
    }

    gettimeofday(&t1, NULL);
    free(sbuf);
    char detail[64];
    snprintf(detail, sizeof(detail), "成功: %d/%d", ok_cnt, count);
    print_metrics("ECHO 基准测试", count, TIME_SUB_US(t1, t0), ok_cnt == count, detail);
}

static void run_save_freq_bench(kvs_cli_t *c, int interval, int total) {
    if (interval <= 0) interval = 10000;
    if (total <= 0) total = interval;
    int win = g_pipe_window > 1 ? g_pipe_window : 64;
    size_t sbuf_cap = (size_t)win * 128 + 1024;
    char *sbuf = (char *)malloc(sbuf_cap);
    char line[256];
    int ok_cnt = 0, saves = 0;

    struct timeval t0, t1;
    gettimeofday(&t0, NULL);

    int done = 0;
    while (done < total) {
        int chunk = interval;
        if (done + chunk > total) chunk = total - done;
        int rem = chunk;
        while (rem > 0) {
            int batch = (rem < win) ? rem : win;
            size_t pos = 0;
            for (int b = 0; b < batch; b++) {
                int idx = done + b;
                char k[64], v[64];
                int kl = snprintf(k, sizeof(k), "save_key_%07d", idx);
                int vl = snprintf(v, sizeof(v), "save_val_%07d", idx);
                pos += (size_t)snprintf(sbuf + pos, sbuf_cap - pos,
                                        "*3\r\n$3\r\nSET\r\n$%d\r\n%s\r\n$%d\r\n%s\r\n",
                                        kl, k, vl, v);
            }
            send_all(c->fd, sbuf, pos);
            for (int b = 0; b < batch; b++) {
                cli_read_line(c, line, sizeof(line));
                if (strcmp(line, "+OK\r\n") == 0) ok_cnt++;
            }
            done += batch;
            rem -= batch;
        }
        cli_send_cmd(c, 1, (const char *[]){ "SAVE" });
        cli_read_line(c, line, sizeof(line));
        saves++;
    }

    gettimeofday(&t1, NULL);
    free(sbuf);
    char title[64], detail[64];
    snprintf(title, sizeof(title), "SAVE (%d/次, 共%d次)", interval, saves);
    snprintf(detail, sizeof(detail), "成功: %d/%d", ok_cnt, total);
    print_metrics(title, total, TIME_SUB_US(t1, t0), ok_cnt == total, detail);
}

/* ---------------- 附加测试：文章 / 大Value / 单步操作 ---------------- */

static void article_testcase(kvs_cli_t *c) {
    FILE *fp = fopen("article.txt", "rb");
    if (!fp) fp = fopen("tests/article.txt", "rb");
    if (!fp) { perror("fopen article.txt"); exit(1); }
    fseek(fp, 0, SEEK_END);
    long len = ftell(fp);
    rewind(fp);
    char *data = (char *)malloc((size_t)len + 1);
    len = (long)fread(data, 1, (size_t)len, fp);
    data[len] = '\0';
    fclose(fp);

    struct timeval t0, t1;
    gettimeofday(&t0, NULL);

    const char *argv[] = { "SET", "article", data };
    size_t argl[] = { 3, 7, (size_t)len };
    size_t req_len;
    char *req = build_cmd(3, argv, argl, &req_len);
    send_all(c->fd, req, req_len);
    free(req);
    long rlen;
    char *r = cli_recv_reply(c, &rlen);
    free(r);

    cli_send_cmd(c, 2, (const char *[]){ "GET", "article" });
    r = cli_recv_reply(c, &rlen);
    gettimeofday(&t1, NULL);

    int ok = (r && rlen == len && memcmp(r, data, (size_t)len) == 0);
    print_metrics("长文章读写校验 (article.txt)", 2, TIME_SUB_US(t1, t0), ok, "逐字节一致");
    free(r);
    free(data);
}

static void bigvalue_testcase(kvs_cli_t *c) {
    const char *names[] = { "array", "rbtree", "hash", "skiptable" };
    const char *cmd_set[] = { "SET", "RSET", "HSET", "SSET" };
    const char *cmd_get[] = { "GET", "RGET", "HGET", "SGET" };
    const char *cmd_del[] = { "DEL", "RDEL", "HDEL", "SDEL" };
    size_t sizes[] = { 1024, 64 * 1024, 1024 * 1024, 10 * 1024 * 1024 };

    for (int e = 0; e < 4; e++) {
        for (int s = 0; s < 4; s++) {
            size_t n = sizes[s];
            char *value = (char *)malloc(n + 1);
            for (size_t i = 0; i < n; i++) value[i] = 'a' + (i * 7 + s) % 26;
            value[n] = '\0';

            const char *argv[] = { cmd_set[e], "bigvalue", value };
            size_t argl[] = { strlen(cmd_set[e]), 8, n };
            size_t req_len;
            char *req = build_cmd(3, argv, argl, &req_len);

            struct timeval t0, t1;
            gettimeofday(&t0, NULL);
            send_all(c->fd, req, req_len);
            char *r = cli_recv_reply(c, NULL);
            int set_ok = r && strcmp(r, "+OK\r\n") == 0;
            free(r);
            free(req);

            cli_send_cmd(c, 2, (const char *[]){ cmd_get[e], "bigvalue" });
            long rlen;
            r = cli_recv_reply(c, &rlen);
            gettimeofday(&t1, NULL);
            int get_ok = r && rlen == (long)n && memcmp(r, value, n) == 0;
            free(r);

            char title[64];
            snprintf(title, sizeof(title), "%s 大Value (%zu KB)", names[e], n / 1024);
            print_metrics(title, 2, TIME_SUB_US(t1, t0), set_ok && get_ok, "逐字节一致");
            free(value);
        }
        cli_send_cmd(c, 2, (const char *[]){ cmd_del[e], "bigvalue" });
        free(cli_recv_reply(c, NULL));
    }
}

static int handle_single_op(kvs_cli_t *c, const char *mode, int count) {
    if (count <= 0) count = 20000;
    const char *eng = "array";
    char kpre[32];

    if (strncasecmp(mode, "r", 1) == 0 && strlen(mode) >= 4) eng = "rbtree";
    else if (strncasecmp(mode, "h", 1) == 0 && strlen(mode) >= 4) eng = "hash";
    else if (strncasecmp(mode, "s", 1) == 0 && strlen(mode) >= 4) eng = "skiptable";

    snprintf(kpre, sizeof(kpre), "%s_key", eng);
    char title[64];
    char upper[32];
    for (int i = 0; mode[i] && i < 31; i++) {
        upper[i] = (char)toupper((unsigned char)mode[i]);
        upper[i + 1] = '\0';
    }

    if (strstr(upper, "SET")) {
        snprintf(title, sizeof(title), "%s 插入", upper);
        return run_bulk_write_op(c, title, upper, kpre, "val_init", 0, count, "+OK\r\n");
    } else if (strstr(upper, "GET")) {
        snprintf(title, sizeof(title), "%s 获取校验", upper);
        return run_bulk_get_verify(c, title, upper, kpre, "val_init", 0, count);
    } else if (strstr(upper, "MOD")) {
        snprintf(title, sizeof(title), "%s 修改", upper);
        return run_bulk_write_op(c, title, upper, kpre, "val_modified", 0, count, "+OK\r\n");
    } else if (strstr(upper, "EXIST")) {
        snprintf(title, sizeof(title), "%s 存在性检查", upper);
        return run_bulk_write_op(c, title, upper, kpre, NULL, 0, count, ":1\r\n");
    } else if (strstr(upper, "DEL")) {
        snprintf(title, sizeof(title), "%s 删除", upper);
        return run_bulk_write_op(c, title, upper, kpre, NULL, 0, count, ":1\r\n");
    }
    return -1;
}

static void print_usage(const char *prog) {
    printf("用法: %s <目标IP> <端口> <模式> [数量] [起始偏移]\n\n", prog);
    printf("  [核心统一命令 (全量/增量/主从通用，仅变动目标主机)]\n");
    printf("    write  [count] [start] : 写入数据 (默认 10w 条；省略 start 时自动检测 DBSIZE 顺延追加)\n");
    printf("    verify [count] [start] : 校验数据 (默认 10w 条，逐条校验内容 100%% 一致)\n\n");
    printf("  [存储引擎与批量专项]\n");
    printf("    array / rbtree / hash / skiptable [count] : 四大引擎独立 SET/GET/MOD/EXIST/DEL (默认 2w 条)\n");
    printf("    batch                             [count] : Pipeline 10w + 原生 MSET/MGET 测试\n");
    printf("    mem                               [count] : system / mempool / jemalloc 三态内存测量\n\n");
    printf("  [附加与综合]\n");
    printf("    article / bigvalue / all                  : 长文本、大Value (1KB~10MB) 或全量套件\n");
}

int main(int argc, char *argv[]) {
    if (argc < 4) {
        print_usage(argv[0]);
        return -1;
    }

    if (getenv("KVS_PIPE_WINDOW")) {
        g_pipe_window = atoi(getenv("KVS_PIPE_WINDOW"));
        if (g_pipe_window < 1) g_pipe_window = 1;
    }
    if (getenv("KVS_THREADS")) {
        g_threads = atoi(getenv("KVS_THREADS"));
        if (g_threads < 1) g_threads = 1;
        if (g_threads > 256) g_threads = 256;
    }

    const char *ip   = argv[1];
    int         port = atoi(argv[2]);
    snprintf(g_target_ip, sizeof(g_target_ip), "%s", ip);
    g_target_port = (unsigned short)port;
    const char *mode = argv[3];
    int         custom_count = (argc >= 5) ? atoi(argv[4]) : 0;
    int         has_start = (argc >= 6);
    int         start_idx = has_start ? atoi(argv[5]) : 0;

    kvs_cli_t *c = cli_connect(ip, (unsigned short)port);

    if (strcasecmp(mode, "write") == 0 || strcasecmp(mode, "insert") == 0 ||
        strcasecmp(mode, "snap_insert") == 0 || strcasecmp(mode, "journal_write") == 0 ||
        strcasecmp(mode, "jouranal_write") == 0) {
        unified_test_write(c, custom_count > 0 ? custom_count : 100000, start_idx, has_start ? 0 : 1);
    } else if (strcasecmp(mode, "snap_write") == 0) {
        unified_test_write(c, custom_count > 0 ? custom_count : 100000, 0, 0);
        cli_send_cmd(c, 1, (const char *[]){ "SAVE" });
        char *r = cli_recv_reply(c, NULL);
        printf("[SAVE] 服务端落盘回复: %s", r ? r : "(null)\n");
        free(r);
    } else if (strcasecmp(mode, "verify") == 0 || strcasecmp(mode, "read") == 0 || strcasecmp(mode, "check") == 0 ||
               strcasecmp(mode, "snap_verify") == 0 || strcasecmp(mode, "journal_verify") == 0 ||
               strcasecmp(mode, "jouranal_verify") == 0 || strcasecmp(mode, "repl_verify") == 0) {
        unified_test_verify(c, custom_count > 0 ? custom_count : 100000, start_idx);
    } else if (strcasecmp(mode, "repl_write1") == 0) {
        unified_test_write(c, custom_count > 0 ? custom_count : 50000, 0, 0);
    } else if (strcasecmp(mode, "repl_write2") == 0) {
        unified_test_write(c, custom_count > 0 ? custom_count : 50000, 50000, 0);
    } else if (strcasecmp(mode, "array") == 0 || strcmp(mode, "1") == 0) {
        engine_functional_suite(c, "array", "", custom_count > 0 ? custom_count : 20000);
    } else if (strcasecmp(mode, "rbtree") == 0 || strcmp(mode, "2") == 0) {
        engine_functional_suite(c, "rbtree", "R", custom_count > 0 ? custom_count : 20000);
    } else if (strcasecmp(mode, "hash") == 0 || strcmp(mode, "3") == 0) {
        engine_functional_suite(c, "hash", "H", custom_count > 0 ? custom_count : 20000);
    } else if (strcasecmp(mode, "skiptable") == 0 || strcmp(mode, "4") == 0) {
        engine_functional_suite(c, "skiptable", "S", custom_count > 0 ? custom_count : 20000);
    } else if (strcasecmp(mode, "batch") == 0 || strcmp(mode, "5") == 0) {
        batch_processing_suite(c, custom_count > 0 ? custom_count : 100000);
    } else if (strcasecmp(mode, "echo") == 0) {
        run_echo_bench(c, custom_count > 0 ? custom_count : 10000);
    } else if (strcasecmp(mode, "write_set") == 0) {
        run_bulk_write_op(c, "SET 批量写入", "SET", "kvs_10w_key", "kvs_10w_val", 0, custom_count > 0 ? custom_count : 10000, "+OK\r\n");
    } else if (strcasecmp(mode, "save_bench") == 0) {
        int interval = custom_count > 0 ? custom_count : 10000;
        int total = (argc >= 6 && atoi(argv[5]) > 0) ? atoi(argv[5]) : interval;
        run_save_freq_bench(c, interval, total);
    } else if (strcasecmp(mode, "mem") == 0 || strcmp(mode, "13") == 0) {
        demo_memory_three_allocators(c, custom_count > 0 ? custom_count : 100000);
    } else if (strcasecmp(mode, "mem_rbtree") == 0) {
        demo_memory_for_engine(c, "rbtree", "RSET", custom_count > 0 ? custom_count : 100000);
    } else if (strcasecmp(mode, "mem_hash") == 0) {
        demo_memory_for_engine(c, "hash", "HSET", custom_count > 0 ? custom_count : 100000);
    } else if (strcasecmp(mode, "article") == 0) {
        article_testcase(c);
    } else if (strcasecmp(mode, "bigvalue") == 0) {
        bigvalue_testcase(c);
    } else if (handle_single_op(c, mode, custom_count) >= 0) {
        /* 单步操作执行完成 */
    } else if (strcasecmp(mode, "all") == 0) {
        int n = custom_count > 0 ? custom_count : 20000;
        engine_functional_suite(c, "array", "", n);
        engine_functional_suite(c, "rbtree", "R", n);
        engine_functional_suite(c, "hash", "H", n);
        engine_functional_suite(c, "skiptable", "S", n);
        batch_processing_suite(c, 100000);
        demo_memory_three_allocators(c, 100000);
    } else {
        print_usage(argv[0]);
        cli_close(c);
        return -1;
    }

    printf("\n>>> 测试执行完毕: %s (失败项: %d)\n", g_fail == 0 ? "ALL PASSED" : "FAILED", g_fail);
    cli_close(c);
    return g_fail ? 1 : 0;
}
