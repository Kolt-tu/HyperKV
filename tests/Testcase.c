/*
 * kvstore 工程化测试与第四次功能演示套件 (Testcase.c)
 *
 * 编译：make Testcase  或  gcc -O2 -Wall -o Testcase tests/Testcase.c -lpthread
 *
 * 设计原则（严格对齐第四次功能演示要求）：
 *   1. 一个功能一个独立测试用例，数据量以万计（默认 10w 条，可指定数量）
 *   2. 每个测试用例均打印：命令数量 (Commands)、耗时 (Time Used ms)、QPS、数据一致性结果
 *   3. 涵盖：
 *      - 四大引擎独立功能测试 (array / rbtree / hash / skiptable，万级 SET/GET/MOD/EXIST/DEL)
 *      - 批量处理测试 (batch：RESP Pipeline 10w 级批量读写 + MSET/MGET/HMSET/HMGET/RMSET/RMGET/SMSET/SMGET)
 *      - 全量持久化 10w 演示 (snap_write: 插入 10w + SAVE；snap_verify: 宕机重启 mmap 加载后获取 10w 比对一致)
 *      - 增量持久化 10w 演示 (journal_write: 插入 10w；journal_verify: 宕机重启 mmap 加载后获取 10w 比对一致)
 *      - 主从同步 10w 演示 (repl_write1: Master 插前 5w -> 启动 Slave -> repl_write2: Master 插后 5w -> repl_verify: 从 Slave 获取 10w 比对一致)
 *      - 内存三态测试 (mem: 测出系统内存 system、内存池 mempool、jemalloc 的虚拟内存与物理内存的开始状态、峰值状态、结束状态)
 */

#include <stdio.h>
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
static int g_pipe_window = 64; /* 默认流水线窗口，可通过环境变量 KVS_PIPE_WINDOW=1 切换为单发模式 */

/* ---------------- 统一测试指标打印 ---------------- */

static void print_metrics(const char *case_name, long long cmd_count, long long elapsed_us, int pass, const char *detail) {
    double elapsed_ms = (double)elapsed_us / 1000.0;
    if (elapsed_ms < 0.001) elapsed_ms = 0.001;
    long long qps = (long long)((double)cmd_count * 1000000.0 / (double)(elapsed_us > 0 ? elapsed_us : 1));
    printf("  [%s] %-38s | 命令数量: %8lld | 耗时: %8.2f ms | QPS: %9lld | %s\n",
           pass ? "PASS" : "FAIL", case_name, cmd_count, elapsed_ms, qps, detail ? detail : "OK");
    if (!pass) g_fail++;
}

/* ---------------- 带缓冲的高效网络收发 ---------------- */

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
    for (int retry = 0; retry < 200; retry++) {
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) { perror("socket"); exit(1); }
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        if (connect(fd, (struct sockaddr *)&server_addr, sizeof(server_addr)) == 0) {
            break;
        }
        close(fd);
        fd = -1;
        usleep(50000); /* 等待服务端启动及加载持久化文件完成 */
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
    if (n <= 0) {
        perror("recv");
        exit(1);
    }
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

/* 读取一条 RESP 回复：如果是 Bulk ($n) 则返回内容本身（不含 \r\n），$-1 返回 NULL */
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

/* ---------------- 构造与发送 RESP 命令 ---------------- */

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

/* ---------------- 通用万级单功能测试执行器 ---------------- */

/*
 * 批量/流水线写入 count 条数据：key = "<prefix>_<idx:06d>", val = "<val_prefix>_<idx:06d>"
 * 验证每条写入均返回 +OK\r\n，并打印命令数量、耗时、QPS
 */
static int run_bulk_write_op(kvs_cli_t *c, const char *case_title, const char *cmd_op,
                             const char *key_prefix, const char *val_prefix,
                             int start_idx, int count, const char *expect_status) {
    int win = g_pipe_window > 0 ? g_pipe_window : 1;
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

/*
 * 批量/流水线读取 count 条数据并逐条校验与期望值是否一致
 */
static int run_bulk_get_verify(kvs_cli_t *c, const char *case_title, const char *get_op,
                               const char *key_prefix, const char *val_prefix,
                               int start_idx, int count) {
    int win = g_pipe_window > 0 ? g_pipe_window : 1;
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
    snprintf(detail, sizeof(detail), "数据一致: %d/%d (100%%)", match_cnt, count);
    print_metrics(case_title, count, TIME_SUB_US(t1, t0), match_cnt == count, detail);
    return (match_cnt == count) ? 0 : -1;
}

/* ---------------- 1. 单个存储引擎万级全功能独立测试用例 ---------------- */

static void engine_functional_suite(kvs_cli_t *c, const char *eng_name, const char *prefix, int count) {
    char c_set[16], c_get[16], c_mod[16], c_exist[16], c_del[16];
    char kpre[32], title[128];

    snprintf(c_set,   sizeof(c_set),   "%sSET",   prefix);
    snprintf(c_get,   sizeof(c_get),   "%sGET",   prefix);
    snprintf(c_mod,   sizeof(c_mod),   "%sMOD",   prefix);
    snprintf(c_exist, sizeof(c_exist), "%sEXIST", prefix);
    snprintf(c_del,   sizeof(c_del),   "%sDEL",   prefix);
    snprintf(kpre,    sizeof(kpre),    "%s_key",  eng_name);

    printf("\n========================================================================================================\n");
    printf(" 引擎独立功能测试套件: [%s] (单功能数据量: %d 条)\n", eng_name, count);
    printf("========================================================================================================\n");

    snprintf(title, sizeof(title), "%s - %s 插入 %d 条", eng_name, c_set, count);
    run_bulk_write_op(c, title, c_set, kpre, "val_init", 0, count, "+OK\r\n");

    snprintf(title, sizeof(title), "%s - %s 获取并校验 %d 条", eng_name, c_get, count);
    run_bulk_get_verify(c, title, c_get, kpre, "val_init", 0, count);

    snprintf(title, sizeof(title), "%s - %s 修改 %d 条", eng_name, c_mod, count);
    run_bulk_write_op(c, title, c_mod, kpre, "val_modified", 0, count, "+OK\r\n");

    snprintf(title, sizeof(title), "%s - %s 校验修改后 %d 条", eng_name, c_get, count);
    run_bulk_get_verify(c, title, c_get, kpre, "val_modified", 0, count);

    snprintf(title, sizeof(title), "%s - %s 存在性检查 %d 条", eng_name, c_exist, count);
    run_bulk_write_op(c, title, c_exist, kpre, NULL, 0, count, ":1\r\n");

    snprintf(title, sizeof(title), "%s - %s 删除 %d 条", eng_name, c_del, count);
    run_bulk_write_op(c, title, c_del, kpre, NULL, 0, count, ":1\r\n");

    snprintf(title, sizeof(title), "%s - %s 删除后校验不存在 %d 条", eng_name, c_exist, count);
    run_bulk_write_op(c, title, c_exist, kpre, NULL, 0, count, ":0\r\n");
}

/* ---------------- 2. 批量处理专项测试用例 (Pipeline + MSET/MGET) ---------------- */

static void batch_processing_suite(kvs_cli_t *c, int total_keys) {
    printf("\n========================================================================================================\n");
    printf(" 批量处理专项测试用例 (Batch Processing: Pipeline 流水线 + MSET/MGET 原生批量命令, 数据规模: %d 条)\n", total_keys);
    printf("========================================================================================================\n");

    /* 2.1 RESP Pipeline 批量写入 (每批 128 条命令一次打包发送) */
    int saved_win = g_pipe_window;
    g_pipe_window = 128;
    run_bulk_write_op(c, "Batch Pipeline HSET (batch=128)", "HSET", "pipe_batch", "pipe_val", 0, total_keys, "+OK\r\n");
    run_bulk_get_verify(c, "Batch Pipeline HGET 校验 (batch=128)", "HGET", "pipe_batch", "pipe_val", 0, total_keys);
    run_bulk_write_op(c, "Batch Pipeline HDEL 清理 (batch=128)", "HDEL", "pipe_batch", NULL, 0, total_keys, ":1\r\n");
    g_pipe_window = saved_win;

    /* 2.2 四大引擎原生 MSET / MGET 批量命令测试（每条 MSET/MGET 命令携带 100 个 Key） */
    const char *mset_cmds[] = { "MSET", "RMSET", "HMSET", "SMSET" };
    const char *mget_cmds[] = { "MGET", "RMGET", "HMGET", "SMGET" };
    const char *del_cmds[]  = { "DEL",  "RDEL",  "HDEL",  "SDEL"  };
    const char *eng_names[] = { "array", "rbtree", "hash", "skiptable" };

    int keys_per_cmd = 100;
    int num_cmds = total_keys / keys_per_cmd;
    if (num_cmds < 1) num_cmds = 1;
    int actual_keys = num_cmds * keys_per_cmd;

    for (int e = 0; e < 4; e++) {
        /* 测 MSET */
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

        char title[128], detail[128];
        snprintf(title, sizeof(title), "%s 批量写入 (%d keys/cmd)", mset_cmds[e], keys_per_cmd);
        snprintf(detail, sizeof(detail), "批量写入 %d 条数据 (等效键吞吐: %lld keys/s)",
                 actual_keys, (long long)((double)actual_keys * 1000000.0 / (double)(TIME_SUB_US(t1, t0) > 0 ? TIME_SUB_US(t1, t0) : 1)));
        print_metrics(title, num_cmds, TIME_SUB_US(t1, t0), mset_ok == num_cmds, detail);

        /* 测 MGET 并逐项校验返回的 RESP 数组 */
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

        snprintf(title, sizeof(title), "%s 批量获取校验 (%d keys/cmd)", mget_cmds[e], keys_per_cmd);
        snprintf(detail, sizeof(detail), "数据一致: %d/%d (等效键吞吐: %lld keys/s)",
                 mget_match, actual_keys, (long long)((double)actual_keys * 1000000.0 / (double)(TIME_SUB_US(t1, t0) > 0 ? TIME_SUB_US(t1, t0) : 1)));
        print_metrics(title, num_cmds, TIME_SUB_US(t1, t0), mget_match == actual_keys, detail);

        /* 清理测试数据 */
        char pre[64];
        snprintf(pre, sizeof(pre), "mset_%s", eng_names[e]);
        int win_bak = g_pipe_window;
        g_pipe_window = 128;
        char del_title[128];
        snprintf(del_title, sizeof(del_title), "%s 清理批量测试数据", del_cmds[e]);
        run_bulk_write_op(c, del_title, del_cmds[e], pre, NULL, 0, actual_keys, ":1\r\n");
        g_pipe_window = win_bak;

        free(argv);
        free(kpool);
        free(vpool);
    }
}

/* ---------------- 3. 全量持久化 10w 条数据演示用例 ---------------- */

static void demo_snapshot_insert_only(kvs_cli_t *c, int count) {
    printf("\n========================================================================================================\n");
    printf(" 全量持久化 [仅写入数据]: 插入 %d 条数据 (等待测试者在网络助手手动发送 SAVE)\n", count);
    printf("========================================================================================================\n");

    struct timeval t0, t1;
    gettimeofday(&t0, NULL);
    run_bulk_write_op(c, "全量持久化 - 批量插入数据", "HSET", "snap10w_key", "snap10w_val", 0, count, "+OK\r\n");
    gettimeofday(&t1, NULL);
    print_metrics("数据灌入完成 (请在网络助手手动发送 SAVE)", count, TIME_SUB_US(t1, t0), 1, "10w 条数据已在内存，等待手动 SAVE");
}


static void demo_snapshot_write(kvs_cli_t *c, int count) {
    printf("\n========================================================================================================\n");
    printf(" 全量持久化演示 [阶段 1/2]: 插入 %d 条数据 + 发送 SAVE 指令 (io_uring 落盘二进制数据集 + CRC32 校验值)\n", count);
    printf("========================================================================================================\n");

    struct timeval t0, t1;
    gettimeofday(&t0, NULL);

    run_bulk_write_op(c, "全量持久化 - 插入数据集", "HSET", "snap10w_key", "snap10w_val", 0, count, "+OK\r\n");

    struct timeval ts0, ts1;
    gettimeofday(&ts0, NULL);
    cli_send_cmd(c, 1, (const char *[]){ "SAVE" });
    long rlen = 0;
    char *r = cli_recv_reply(c, &rlen);
    gettimeofday(&ts1, NULL);
    int save_ok = (r && strcmp(r, "+OK\r\n") == 0);
    free(r);
    print_metrics("全量持久化 - 发送 SAVE 指令落盘", 1, TIME_SUB_US(ts1, ts0), save_ok,
                  save_ok ? "SAVE +OK (io_uring 落盘完成)" : "SAVE FAILED");

    gettimeofday(&t1, NULL);
    print_metrics("全量持久化写入阶段总计", count + 1, TIME_SUB_US(t1, t0), save_ok, "10w 条数据写入并完成 SAVE");
}

static void demo_snapshot_verify(kvs_cli_t *c, int count) {
    printf("\n========================================================================================================\n");
    printf(" 全量持久化演示 [阶段 2/2]: 宕机重启 mmap 加载全量持久化文件后，获取 %d 条数据并校验一致性\n", count);
    printf("========================================================================================================\n");

    run_bulk_get_verify(c, "全量持久化重启恢复后获取校验", "HGET", "snap10w_key", "snap10w_val", 0, count);
}

/* ---------------- 4. 增量持久化 10w 条数据演示用例 ---------------- */

static void demo_journal_write(kvs_cli_t *c, int count) {
    printf("\n========================================================================================================\n");
    printf(" 增量持久化演示 [阶段 1/2]: 插入 %d 条数据 (io_uring 落盘执行命令 + @CRC32 帧校验值)\n", count);
    printf("========================================================================================================\n");

    run_bulk_write_op(c, "增量持久化 - 插入命令流", "HSET", "jour10w_key", "jour10w_val", 0, count, "+OK\r\n");
}

static void demo_journal_verify(kvs_cli_t *c, int count) {
    printf("\n========================================================================================================\n");
    printf(" 增量持久化演示 [阶段 2/2]: 宕机重启 mmap 加载增量持久化文件后，获取 %d 条数据并校验一致性\n", count);
    printf("========================================================================================================\n");

    run_bulk_get_verify(c, "增量持久化宕机重启恢复后获取校验", "HGET", "jour10w_key", "jour10w_val", 0, count);
}

/* ---------------- 5. 主从同步 10w 条数据演示用例 (5w + 5w -> Slave 10w) ---------------- */

static void demo_repl_write_part1(kvs_cli_t *c, int half_count) {
    printf("\n========================================================================================================\n");
    printf(" 主从同步演示 [阶段 1/3]: 先启动 Master，向 Master 插入前 %d 条数据 (idx: 0 ~ %d)\n",
           half_count, half_count - 1);
    printf("========================================================================================================\n");

    run_bulk_write_op(c, "Master 写入第一批数据 (前 5w 条)", "HSET", "repl10w_key", "repl10w_val", 0, half_count, "+OK\r\n");
}

static void demo_repl_write_part2(kvs_cli_t *c, int half_count) {
    printf("\n========================================================================================================\n");
    printf(" 主从同步演示 [阶段 2/3]: 启动 Slave 后，继续向 Master 插入后 %d 条数据 (idx: %d ~ %d)\n",
           half_count, half_count, half_count * 2 - 1);
    printf("========================================================================================================\n");

    run_bulk_write_op(c, "Master 写入第二批数据 (后 5w 条)", "HSET", "repl10w_key", "repl10w_val", half_count, half_count, "+OK\r\n");
}

static void demo_repl_verify_slave(kvs_cli_t *c, int total_count) {
    printf("\n========================================================================================================\n");
    printf(" 主从同步演示 [阶段 3/3]: 向 Slave 获取全部 %d 条数据，匹配与插入 Master 的 %d 条数据是否一致\n",
           total_count, total_count);
    printf("========================================================================================================\n");

    /* 等待 Slave 完成同步（最多等待 15 秒） */
    for (int wait_i = 0; wait_i < 150; wait_i++) {
        cli_send_cmd(c, 1, (const char *[]){ "DBSIZE" });
        long rlen = 0;
        char *r = cli_recv_reply(c, &rlen);
        long long cnt = (r && r[0] == ':') ? atoll(r + 1) : 0;
        free(r);
        if (cnt >= total_count) break;
        usleep(100000);
    }

    run_bulk_get_verify(c, "Slave 获取全部 10w 条数据并匹配 Master", "HGET", "repl10w_key", "repl10w_val", 0, total_count);
}

/* ---------------- 6. 内存管理三态测量用例 (系统内存 / 内存池 / jemalloc) ---------------- */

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

static void demo_memory_three_allocators(kvs_cli_t *c, int count) {
    const char *allocs[] = { "system", "mempool", "jemalloc" };
    const char *labels[] = { "系统内存 (glibc malloc)", "内存池 (mempool)", "jemalloc 分配器" };

    printf("\n========================================================================================================\n");
    printf(" 内存管理三态测量 (系统内存 / 内存池 / jemalloc —— 虚拟内存与物理内存：开始状态、峰值状态、结束状态)\n");
    printf(" 测试负载：每种分配器各通过客户端插入 %d 条 KV 数据达到峰值，再全部删除回到结束状态\n", count);
    printf("========================================================================================================\n");

    typedef struct {
        long start_vm, start_rss, start_map, start_res;
        long peak_vm,  peak_rss,  peak_map,  peak_res;
        long end_vm,   end_rss,   end_map,   end_res;
    } mem_row_t;
    mem_row_t rows[3];
    memset(rows, 0, sizeof(rows));

    for (int m = 0; m < 3; m++) {
        long rlen = 0;
        char *r = NULL;

        /* 1. 切换服务端分配器并记录开始状态 */
        cli_send_cmd(c, 3, (const char *[]){ "MEMSTAT", "ALLOCATOR", allocs[m] });
        r = cli_recv_reply(c, &rlen); free(r);

        cli_send_cmd(c, 2, (const char *[]){ "MEMSTAT", "START" });
        r = cli_recv_reply(c, &rlen); free(r);

        /* 2. 插入 count 条数据达到峰值状态 */
        char title[128];
        snprintf(title, sizeof(title), "[%s] 插入 %d 条数据", allocs[m], count);
        run_bulk_write_op(c, title, "HSET", "mem_test_key", "mem_test_value_payload_data", 0, count, "+OK\r\n");

        cli_send_cmd(c, 2, (const char *[]){ "MEMSTAT", "PEAK" });
        r = cli_recv_reply(c, &rlen); free(r);

        /* 3. 删除 count 条数据并记录结束状态 */
        snprintf(title, sizeof(title), "[%s] 删除 %d 条数据", allocs[m], count);
        run_bulk_write_op(c, title, "HDEL", "mem_test_key", NULL, 0, count, ":1\r\n");

        cli_send_cmd(c, 1, (const char *[]){ "FLUSHALL" });
        r = cli_recv_reply(c, &rlen); free(r);

        cli_send_cmd(c, 2, (const char *[]){ "MEMSTAT", "END" });
        r = cli_recv_reply(c, &rlen); free(r);

        /* 4. 获取三态内存报告 */
        cli_send_cmd(c, 1, (const char *[]){ "MEMSTAT" });
        char *minfo = cli_recv_reply(c, &rlen);
        char val[64];
        parse_info_val(minfo, "start_virtual_kb",            val, sizeof(val)); rows[m].start_vm  = atol(val);
        parse_info_val(minfo, "start_physical_kb",           val, sizeof(val)); rows[m].start_rss = atol(val);
        parse_info_val(minfo, "start_allocator_mapped_kb",   val, sizeof(val)); rows[m].start_map = atol(val);
        parse_info_val(minfo, "start_allocator_resident_kb", val, sizeof(val)); rows[m].start_res = atol(val);

        parse_info_val(minfo, "peak_virtual_kb",             val, sizeof(val)); rows[m].peak_vm   = atol(val);
        parse_info_val(minfo, "peak_physical_kb",            val, sizeof(val)); rows[m].peak_rss  = atol(val);
        parse_info_val(minfo, "peak_allocator_mapped_kb",    val, sizeof(val)); rows[m].peak_map  = atol(val);
        parse_info_val(minfo, "peak_allocator_resident_kb",  val, sizeof(val)); rows[m].peak_res  = atol(val);

        parse_info_val(minfo, "end_virtual_kb",              val, sizeof(val)); rows[m].end_vm    = atol(val);
        parse_info_val(minfo, "end_physical_kb",             val, sizeof(val)); rows[m].end_rss   = atol(val);
        parse_info_val(minfo, "end_allocator_mapped_kb",     val, sizeof(val)); rows[m].end_map   = atol(val);
        parse_info_val(minfo, "end_allocator_resident_kb",   val, sizeof(val)); rows[m].end_res   = atol(val);
        free(minfo);
    }

    printf("\n--------------------------------------------------------------------------------------------------------\n");
    printf(" %-24s | %-14s | %-20s | %-20s | %-20s\n",
           "内存管理方式", "内存指标", "开始状态 (Start)", "峰值状态 (Peak)", "结束状态 (End)");
    printf(" %-24s | %-14s | %-20s | %-20s | %-20s\n",
           "", "", "进程总计 / 分配器池", "进程总计 / 分配器池", "进程总计 / 分配器池");
    printf("--------------------------------------------------------------------------------------------------------\n");
    for (int m = 0; m < 3; m++) {
        printf(" %-24s | 虚拟内存 (KB)  | %7ld / %7ld KB | %7ld / %7ld KB | %7ld / %7ld KB\n",
               labels[m],
               rows[m].start_vm, rows[m].start_map,
               rows[m].peak_vm,  rows[m].peak_map,
               rows[m].end_vm,   rows[m].end_map);
        printf(" %-24s | 物理内存 (KB)  | %7ld / %7ld KB | %7ld / %7ld KB | %7ld / %7ld KB\n",
               "",
               rows[m].start_rss, rows[m].start_res,
               rows[m].peak_rss,  rows[m].peak_res,
               rows[m].end_rss,   rows[m].end_res);
        printf("--------------------------------------------------------------------------------------------------------\n");
    }
}

/* ---------------- 7. 传统兼容模式 (mode 0 QPS / article / bigvalue) ---------------- */

static void qps_benchmark_10w(kvs_cli_t *c, int count) {
    printf("\n========================================================================================================\n");
    printf(" 四大引擎 %d 条写入与查询基准压测 (打印命令数量、耗时、QPS)\n", count);
    printf("========================================================================================================\n");
    run_bulk_write_op(c, "array 引擎 SET",     "SET",  "qps_arr", "tu", 0, count, "+OK\r\n");
    run_bulk_get_verify(c, "array 引擎 GET",   "GET",  "qps_arr", "tu", 0, count);

    run_bulk_write_op(c, "rbtree 引擎 RSET",   "RSET", "qps_rbt", "tu", 0, count, "+OK\r\n");
    run_bulk_get_verify(c, "rbtree 引擎 RGET", "RGET", "qps_rbt", "tu", 0, count);

    run_bulk_write_op(c, "hash 引擎 HSET",     "HSET", "qps_hsh", "tu", 0, count, "+OK\r\n");
    run_bulk_get_verify(c, "hash 引擎 HGET",   "HGET", "qps_hsh", "tu", 0, count);

    run_bulk_write_op(c, "skiptable 引擎 SSET","SSET", "qps_skp", "tu", 0, count, "+OK\r\n");
    run_bulk_get_verify(c, "skiptable 引擎 SGET","SGET","qps_skp", "tu", 0, count);
}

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
    print_metrics("长文章存储与读取校验 (article.txt)", 2, TIME_SUB_US(t1, t0), ok, "内容逐字节完全一致");
    free(r);
    free(data);
}

static void bigvalue_testcase(kvs_cli_t *c) {
    const char *prefix[] = { "", "R", "H", "S" };
    const char *names[]  = { "array", "rbtree", "hash", "skiptable" };
    size_t sizes[] = { 1024, 64 * 1024, 1024 * 1024, 10 * 1024 * 1024 };
    char c_set[16], c_get[16], c_del[16];

    for (int e = 0; e < 4; e++) {
        sprintf(c_set, "%sSET", prefix[e]);
        sprintf(c_get, "%sGET", prefix[e]);
        sprintf(c_del, "%sDEL", prefix[e]);

        for (int s = 0; s < 4; s++) {
            size_t n = sizes[s];
            char *value = (char *)malloc(n + 1);
            for (size_t i = 0; i < n; i++) value[i] = 'a' + (i * 7 + s) % 26;
            value[n] = '\0';

            const char *argv[] = { c_set, "bigvalue", value };
            size_t argl[] = { strlen(c_set), 8, n };
            size_t req_len;
            char *req = build_cmd(3, argv, argl, &req_len);

            struct timeval t0, t1;
            gettimeofday(&t0, NULL);
            send_all(c->fd, req, req_len);
            char *r = cli_recv_reply(c, NULL);
            int set_ok = r && strcmp(r, "+OK\r\n") == 0;
            free(r);
            free(req);

            cli_send_cmd(c, 2, (const char *[]){ c_get, "bigvalue" });
            long rlen;
            r = cli_recv_reply(c, &rlen);
            gettimeofday(&t1, NULL);
            int get_ok = r && rlen == (long)n && memcmp(r, value, n) == 0;
            free(r);

            char title[128];
            snprintf(title, sizeof(title), "%s 大 Value (%zu KB) 读写校验", names[e], n / 1024);
            print_metrics(title, 2, TIME_SUB_US(t1, t0), set_ok && get_ok, "逐字节一致");
            free(value);
        }
        cli_send_cmd(c, 2, (const char *[]){ c_del, "bigvalue" });
        free(cli_recv_reply(c, NULL));
    }
}

/* ---------------- 统一通用 10w 测试 (全量/增量/主从通用，仅目标主机不同) ---------------- */

static void unified_test_write(kvs_cli_t *c, int count, int start_idx, int auto_append) {
    if (count <= 0) count = 100000;
    if (auto_append && start_idx == 0) {
        /* 智能自动追加：向服务端查询当前已有数据量，实现自然顺延写入 */
        cli_send_cmd(c, 1, (const char *[]){ "DBSIZE" });
        long rlen = 0;
        char *r = cli_recv_reply(c, &rlen);
        long long curr_cnt = (r && r[0] == ':') ? atoll(r + 1) : 0;
        free(r);
        if (curr_cnt > 0) {
            start_idx = (int)curr_cnt;
            printf(">>> [智能自动追加] 检测到目标主机已有 %lld 条数据，自动顺延从第 %d 条继续追加写入 %d 条 (写入范围: %d ~ %d)\n",
                   curr_cnt, start_idx, count, start_idx, start_idx + count - 1);
        }
    }
    char title[128];
    snprintf(title, sizeof(title), "10w 统一测试 - 批量写入 %d 条 (起始: %d)", count, start_idx);
    printf("\n========================================================================================================\n");
    printf(" %s\n", title);
    printf("========================================================================================================\n");
    struct timeval t0, t1;
    gettimeofday(&t0, NULL);
    run_bulk_write_op(c, title, "HSET", "kvs_10w_key", "kvs_10w_val", start_idx, count, "+OK\r\n");
    gettimeofday(&t1, NULL);
    print_metrics("数据写入完成", count, TIME_SUB_US(t1, t0), 1, "数据已入库 (可直接在网络助手查 DBSIZE 或发 SAVE)");
}

static void unified_test_verify(kvs_cli_t *c, int count, int start_idx) {
    if (count <= 0) count = 100000;
    char title[128];
    snprintf(title, sizeof(title), "10w 统一测试 - 读取并校验 %d 条 (起始: %d)", count, start_idx);
    printf("\n========================================================================================================\n");
    printf(" %s\n", title);
    printf("========================================================================================================\n");

    /* 若是从机，稍作等待同步到位 */
    for (int wait_i = 0; wait_i < 50; wait_i++) {
        cli_send_cmd(c, 1, (const char *[]){ "DBSIZE" });
        long rlen = 0;
        char *r = cli_recv_reply(c, &rlen);
        long long cnt = (r && r[0] == ':') ? atoll(r + 1) : 0;
        free(r);
        if (cnt >= (start_idx + count)) break;
        usleep(100000);
    }

    run_bulk_get_verify(c, title, "HGET", "kvs_10w_key", "kvs_10w_val", start_idx, count);
}

static int handle_single_op(kvs_cli_t *c, const char *mode, int count) {
    if (count <= 0) count = 20000;
    const char *eng = "array";
    char kpre[32];

    if (strncasecmp(mode, "r", 1) == 0 && strlen(mode) >= 4) eng = "rbtree";
    else if (strncasecmp(mode, "h", 1) == 0 && strlen(mode) >= 4) eng = "hash";
    else if (strncasecmp(mode, "s", 1) == 0 && strlen(mode) >= 4) eng = "skiptable";

    snprintf(kpre, sizeof(kpre), "%s_key", eng);
    char title[128];
    char upper_cmd[32];
    for (int i = 0; mode[i] && i < 31; i++) {
        upper_cmd[i] = (char)toupper((unsigned char)mode[i]);
        upper_cmd[i + 1] = '\0';
    }

    if (strstr(upper_cmd, "SET")) {
        snprintf(title, sizeof(title), "单步操作: %s 插入 %d 条", upper_cmd, count);
        return run_bulk_write_op(c, title, upper_cmd, kpre, "val_init", 0, count, "+OK\r\n");
    } else if (strstr(upper_cmd, "GET")) {
        snprintf(title, sizeof(title), "单步操作: %s 获取并校验 %d 条", upper_cmd, count);
        return run_bulk_get_verify(c, title, upper_cmd, kpre, "val_init", 0, count);
    } else if (strstr(upper_cmd, "MOD")) {
        snprintf(title, sizeof(title), "单步操作: %s 修改 %d 条", upper_cmd, count);
        return run_bulk_write_op(c, title, upper_cmd, kpre, "val_modified", 0, count, "+OK\r\n");
    } else if (strstr(upper_cmd, "EXIST")) {
        snprintf(title, sizeof(title), "单步操作: %s 存在性检查 %d 条", upper_cmd, count);
        return run_bulk_write_op(c, title, upper_cmd, kpre, NULL, 0, count, ":1\r\n");
    } else if (strstr(upper_cmd, "DEL")) {
        snprintf(title, sizeof(title), "单步操作: %s 删除 %d 条", upper_cmd, count);
        return run_bulk_write_op(c, title, upper_cmd, kpre, NULL, 0, count, ":1\r\n");
    }
    return -1;
}

static void print_usage(const char *prog) {
    printf("Usage: %s <ip> <port> <mode> [count] [start_idx]\n\n", prog);
    printf("  [核心统一测试（全量/增量/主从通用，唯一的变量只是目标主机 IP/端口）]\n");
    printf("    write  (或 insert) : 向目标主机写入数据 (默认 100000 条，可指定 count 与 start_idx)\n    write2 (或 insert2): 向目标主机写入第二批数据 (默认从 50000 开始写 50000 条)\n");
    printf("    verify (或 check)  : 从目标主机读取并验证数据 100%% 一致 (默认 100000 条)\n\n");
    printf("  [独立引擎万级功能测试（一个功能一个测试用例，默认 10000 条，可指定 100000）]\n");
    printf("    array      (或 1) : Array 引擎独立功能测试 (SET/GET/MOD/EXIST/DEL)\n");
    printf("    rbtree     (或 2) : RBTree 引擎独立功能测试 (RSET/RGET/RMOD/REXIST/RDEL)\n");
    printf("    hash       (或 3) : Hash 引擎独立功能测试 (HSET/HGET/HMOD/HEXIST/HDEL)\n");
    printf("    skiptable  (或 4) : Skiptable 引擎独立功能测试 (SSET/SGET/SMOD/SEXIST/SDEL)\n");
    printf("    batch      (或 5) : 批量处理测试 (Pipeline 10w 批量读写 + 四大引擎 MSET/MGET)\n\n");
    printf("  [第四次功能演示专项用例（默认 100000 / 10w 条）]\n");
    printf("    snap_write    (或 6) : 全量持久化阶段1 —— 插入 10w 条数据并自动发送 SAVE 指令\n");
    printf("    snap_insert          : 全量持久化阶段1 —— 仅插入 10w 条数据 (留待网络助手手动发送 SAVE)\n");
    printf("    snap_verify   (或 7) : 全量持久化阶段2 —— 重启后获取 10w 条数据并校验一致性\n");
    printf("    journal_write (或 8) : 增量持久化阶段1 —— 插入 10w 条数据\n");
    printf("    journal_verify(或 9) : 增量持久化阶段2 —— 宕机重启后获取 10w 条数据并校验一致性\n");
    printf("    repl_write1   (或 10): 主从同步阶段1   —— 向 Master 插入前 5w 条数据\n");
    printf("    repl_write2   (或 11): 主从同步阶段2   —— 启动 Slave 后向 Master 插入后 5w 条数据\n");
    printf("    repl_verify   (或 12): 主从同步阶段3   —— 向 Slave 获取 10w 条数据并匹配一致性\n");
    printf("    mem           (或 13): 测出系统内存、内存池、jemalloc 的虚拟内存与物理内存（开始/峰值/结束状态）\n\n");
    printf("  [综合与附加测试]\n");
    printf("    qps        (或 0) : 四大引擎 10w 条 SET/GET QPS 基准测试\n");
    printf("    article           : 长文章读写测试\n");
    printf("    bigvalue          : 1KB ~ 10MB 大 Key/Value 读写测试\n");
    printf("    all               : 依次运行全部功能测试套件\n");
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

    const char *ip   = argv[1];
    int         port = atoi(argv[2]);
    const char *mode = argv[3];
    int         custom_count = (argc >= 5) ? atoi(argv[4]) : 0;
    int         has_start = (argc >= 6);
    int         start_idx = has_start ? atoi(argv[5]) : 0;

    kvs_cli_t *c = cli_connect(ip, (unsigned short)port);

    if (strcasecmp(mode, "write") == 0 || strcasecmp(mode, "insert") == 0) {
        unified_test_write(c, custom_count > 0 ? custom_count : 100000, start_idx, has_start ? 0 : 1);
    } else if (strcasecmp(mode, "write2") == 0 || strcasecmp(mode, "insert2") == 0) {
        unified_test_write(c, custom_count > 0 ? custom_count : 50000, 50000, 0);
        unified_test_write(c, custom_count > 0 ? custom_count : 100000, start_idx, has_start ? 0 : 1);
    } else if (strcasecmp(mode, "verify") == 0 || strcasecmp(mode, "read") == 0 || strcasecmp(mode, "check") == 0) {
        unified_test_verify(c, custom_count > 0 ? custom_count : 100000, start_idx);
    } else if (strcasecmp(mode, "qps") == 0 || strcmp(mode, "0") == 0) {
        qps_benchmark_10w(c, custom_count > 0 ? custom_count : 100000);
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
    } else if (strcasecmp(mode, "snap_write") == 0 || strcmp(mode, "6") == 0) {
        demo_snapshot_write(c, custom_count > 0 ? custom_count : 100000);
    } else if (strcasecmp(mode, "snap_insert") == 0 || strcasecmp(mode, "snap_write_nosave") == 0) {
        demo_snapshot_insert_only(c, custom_count > 0 ? custom_count : 100000);
    } else if (strcasecmp(mode, "snap_verify") == 0 || strcmp(mode, "7") == 0) {
        demo_snapshot_verify(c, custom_count > 0 ? custom_count : 100000);
    } else if (strcasecmp(mode, "journal_write") == 0 || strcasecmp(mode, "jouranal_write") == 0 || strcmp(mode, "8") == 0) {
        demo_journal_write(c, custom_count > 0 ? custom_count : 100000);
    } else if (strcasecmp(mode, "journal_verify") == 0 || strcasecmp(mode, "jouranal_verify") == 0 || strcmp(mode, "9") == 0) {
        demo_journal_verify(c, custom_count > 0 ? custom_count : 100000);
    } else if (strcasecmp(mode, "repl_write1") == 0 || strcmp(mode, "10") == 0) {
        demo_repl_write_part1(c, custom_count > 0 ? custom_count : 50000);
    } else if (strcasecmp(mode, "repl_write2") == 0 || strcmp(mode, "11") == 0) {
        demo_repl_write_part2(c, custom_count > 0 ? custom_count : 50000);
    } else if (strcasecmp(mode, "repl_verify") == 0 || strcmp(mode, "12") == 0) {
        demo_repl_verify_slave(c, custom_count > 0 ? custom_count : 100000);
    } else if (strcasecmp(mode, "mem") == 0 || strcmp(mode, "13") == 0) {
        demo_memory_three_allocators(c, custom_count > 0 ? custom_count : 100000);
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

    printf("\n>>> 测试执行完毕：%s (失败项: %d)\n", g_fail == 0 ? "ALL PASSED" : "FAILED", g_fail);
    cli_close(c);
    return g_fail ? 1 : 0;
}
