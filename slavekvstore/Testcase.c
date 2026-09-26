/*
 * kvstore 测试用例（RESP 协议版）
 * 编译：gcc -O2 -o Testcase slavekvstore/Testcase.c
 * 运行：./Testcase <ip> <port> <mode>
 *   mode 0：四个引擎各 10w 次 SET，测 QPS
 *   mode 1：功能测试（四个引擎 SET/GET/MOD/EXIST/DEL + pipeline 多条命令一次发送）
 *   mode 2：长文章测试（读取 article.txt 存入再读出比对）
 *   mode 3：大 key / 大 value 测试（1KB ~ 10MB，四个引擎写入再读出逐字节比对）
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/time.h>

#define TIME_SUB_MS(tv1, tv2) ((tv1.tv_sec - tv2.tv_sec) * 1000 + (tv1.tv_usec - tv2.tv_usec) / 1000)

static int g_fail = 0;

/* ---------------- 网络收发 ---------------- */

static void send_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, 0);
        if (n <= 0) { perror("send"); exit(1); }
        off += n;
    }
}

static void recv_exact(int fd, char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = recv(fd, buf + off, len - off, 0);
        if (n <= 0) { perror("recv"); exit(1); }
        off += n;
    }
}

// 读一行（到 \r\n 为止，包含 \r\n），返回长度
static int recv_line(int fd, char *buf, int max) {
    int n = 0;
    while (n < max - 1) {
        if (recv(fd, buf + n, 1, 0) != 1) { perror("recv"); exit(1); }
        n++;
        if (n >= 2 && buf[n - 2] == '\r' && buf[n - 1] == '\n') break;
    }
    buf[n] = '\0';
    return n;
}

/*
 * 读一个完整的 RESP 回复
 *   +OK / -ERR / :1 直接返回这一行（malloc 的字符串，调用方 free）
 *   $n 批量字符串：返回内容本身（不含 $n\r\n 和结尾 \r\n），*out_len 为长度
 *   $-1 返回 NULL
 */
static char *recv_reply(int fd, long *out_len) {
    char line[128];
    recv_line(fd, line, sizeof(line));
    if (line[0] == '$') {
        long len = atol(line + 1);
        if (len < 0) { if (out_len) *out_len = -1; return NULL; }
        char *data = malloc(len + 2);
        recv_exact(fd, data, len + 2);   // 内容 + \r\n
        data[len] = '\0';
        if (out_len) *out_len = len;
        return data;
    }
    if (out_len) *out_len = strlen(line);
    return strdup(line);
}

/* ---------------- 构造 RESP 请求 ---------------- */

// 把 argc 个参数编码为 *argc\r\n$len\r\narg\r\n...，返回 malloc 的缓冲区
static char *build_cmd(int argc, const char **argv, const size_t *argl, size_t *out_len) {
    size_t total = 32;
    for (int i = 0; i < argc; i++) total += argl[i] + 32;
    char *buf = malloc(total);
    size_t pos = sprintf(buf, "*%d\r\n", argc);
    for (int i = 0; i < argc; i++) {
        pos += sprintf(buf + pos, "$%zu\r\n", argl[i]);
        memcpy(buf + pos, argv[i], argl[i]);
        pos += argl[i];
        buf[pos++] = '\r';
        buf[pos++] = '\n';
    }
    *out_len = pos;
    return buf;
}

static void send_cmd(int fd, int argc, const char **argv) {
    size_t argl[8];
    for (int i = 0; i < argc; i++) argl[i] = strlen(argv[i]);
    size_t len;
    char *buf = build_cmd(argc, argv, argl, &len);
    send_all(fd, buf, len);
    free(buf);
}

// 发送一条命令，检查回复是否等于 expect（expect 为 NULL 表示期望 $-1）
static void check(int fd, const char *casename, const char *expect, int argc, const char **argv) {
    send_cmd(fd, argc, argv);
    long len;
    char *r = recv_reply(fd, &len);
    int ok = (expect == NULL) ? (r == NULL) : (r && strcmp(r, expect) == 0);
    if (ok) {
        printf("  PASS  %s\n", casename);
    } else {
        printf("  FAIL  %s: got '%s', expect '%s'\n", casename, r ? r : "(nil)", expect ? expect : "(nil)");
        g_fail++;
    }
    free(r);
}

/* ---------------- 连接 ---------------- */

int connect_tcpserver(const char *ip, unsigned short port) {
    int connfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in server_addr;
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = inet_addr(ip);
    server_addr.sin_port = htons(port);
    if (connect(connfd, (struct sockaddr *)&server_addr, sizeof(server_addr)) != 0) {
        perror("connect");
        exit(1);
    }
    return connfd;
}

/* ---------------- mode 0：10w QPS ---------------- */

static void qps_testcase_10w(int fd, const char *setcmd, const char *name) {
    int count = 100000;
    char key[32];
    char line[128];
    struct timeval tv_begin, tv_end;
    gettimeofday(&tv_begin, NULL);
    for (int i = 0; i < count; i++) {
        sprintf(key, "teacher%06d", i);
        const char *argv[] = { setcmd, key, "tu" };
        send_cmd(fd, 3, argv);
        recv_line(fd, line, sizeof(line));
        if (strcmp(line, "+OK\r\n") != 0) {
            printf("==> FAILED -> %s %s, got '%s'\n", setcmd, key, line);
            exit(1);
        }
    }
    gettimeofday(&tv_end, NULL);
    int time_used = TIME_SUB_MS(tv_end, tv_begin);
    printf("%s testcase --> timeused:%d, qps:%d\n", name, time_used, count * 1000 / (time_used ? time_used : 1));
}

/* ---------------- mode 1：功能测试 ---------------- */

static void function_testcase(int fd) {
    const char *prefix[] = { "", "R", "H", "S" };
    const char *names[]  = { "array", "rbtree", "hash", "skiptable" };
    char c_set[16], c_get[16], c_mod[16], c_exist[16], c_del[16];

    for (int e = 0; e < 4; e++) {
        printf("[%s]\n", names[e]);
        sprintf(c_set, "%sSET", prefix[e]);
        sprintf(c_get, "%sGET", prefix[e]);
        sprintf(c_mod, "%sMOD", prefix[e]);
        sprintf(c_exist, "%sEXIST", prefix[e]);
        sprintf(c_del, "%sDEL", prefix[e]);

        check(fd, "SET 新 key",           "+OK\r\n",  3, (const char *[]){ c_set, "func_k1", "v1" });
        check(fd, "GET",                  "v1",       2, (const char *[]){ c_get, "func_k1" });
        check(fd, "SET 已存在 key 覆盖",  "+OK\r\n",  3, (const char *[]){ c_set, "func_k1", "v1b" });
        check(fd, "GET 覆盖后的值",       "v1b",      2, (const char *[]){ c_get, "func_k1" });
        check(fd, "MOD",                  "+OK\r\n",  3, (const char *[]){ c_mod, "func_k1", "v2" });
        check(fd, "GET 修改后的值",       "v2",       2, (const char *[]){ c_get, "func_k1" });
        check(fd, "EXIST 存在",           ":1\r\n",   2, (const char *[]){ c_exist, "func_k1" });
        check(fd, "DEL 存在",             ":1\r\n",   2, (const char *[]){ c_del, "func_k1" });
        check(fd, "DEL 不存在",           ":0\r\n",   2, (const char *[]){ c_del, "func_k1" });
        check(fd, "EXIST 不存在",         ":0\r\n",   2, (const char *[]){ c_exist, "func_k1" });
        check(fd, "GET 不存在",           NULL,       2, (const char *[]){ c_get, "func_k1" });
        check(fd, "MOD 不存在",           "-ERR no such key\r\n", 3, (const char *[]){ c_mod, "func_k1", "x" });
        check(fd, "value 含空格和换行",   "+OK\r\n",  3, (const char *[]){ c_set, "func k2", "a b\r\nc" });
        check(fd, "读出含空格和换行",     "a b\r\nc", 2, (const char *[]){ c_get, "func k2" });
        check(fd, "清理",                 ":1\r\n",   2, (const char *[]){ c_del, "func k2" });
    }

    printf("[pipeline：6 条命令一次发送]\n");
    const char *pipe_cmd =
        "*3\r\n$3\r\nSET\r\n$6\r\npipe_k\r\n$2\r\nv1\r\n"
        "*2\r\n$3\r\nGET\r\n$6\r\npipe_k\r\n"
        "*3\r\n$3\r\nMOD\r\n$6\r\npipe_k\r\n$2\r\nv2\r\n"
        "*2\r\n$5\r\nEXIST\r\n$6\r\npipe_k\r\n"
        "*2\r\n$3\r\nDEL\r\n$6\r\npipe_k\r\n"
        "*2\r\n$3\r\nGET\r\n$6\r\npipe_k\r\n";
    const char *pipe_expect = "+OK\r\n$2\r\nv1\r\n+OK\r\n:1\r\n:1\r\n$-1\r\n";
    send_all(fd, pipe_cmd, strlen(pipe_cmd));
    size_t elen = strlen(pipe_expect);
    char *got = malloc(elen + 1);
    recv_exact(fd, got, elen);
    got[elen] = '\0';
    if (strcmp(got, pipe_expect) == 0) printf("  PASS  pipeline 回复顺序与内容正确\n");
    else { printf("  FAIL  pipeline: got '%s'\n", got); g_fail++; }
    free(got);

    printf("[管理命令]\n");
    check(fd, "PING",         "+PONG\r\n", 1, (const char *[]){ "PING" });
    check(fd, "SAVE",         "+OK\r\n",   1, (const char *[]){ "SAVE" });
    check(fd, "未知命令",     "-ERR unknown command 'FOO'\r\n", 1, (const char *[]){ "FOO" });
    check(fd, "参数个数错误", "-ERR wrong number of arguments for 'SET' command\r\n", 2, (const char *[]){ "SET", "k" });
}

/* ---------------- mode 2：长文章 ---------------- */

static void article_testcase(int fd) {
    FILE *fp = fopen("article.txt", "rb");
    if (!fp) fp = fopen("slavekvstore/article.txt", "rb");
    if (!fp) { perror("fopen article.txt"); exit(1); }
    fseek(fp, 0, SEEK_END);
    long len = ftell(fp);
    rewind(fp);
    char *data = malloc(len + 1);
    len = fread(data, 1, len, fp);
    data[len] = '\0';
    fclose(fp);

    const char *argv[] = { "SET", "article", data };
    size_t argl[] = { 3, 7, (size_t)len };
    size_t req_len;
    char *req = build_cmd(3, argv, argl, &req_len);
    send_all(fd, req, req_len);
    free(req);
    long rlen;
    char *r = recv_reply(fd, &rlen);
    printf("SET article (%ld 字节) -> %s", len, r);
    free(r);

    send_cmd(fd, 2, (const char *[]){ "GET", "article" });
    r = recv_reply(fd, &rlen);
    if (r && rlen == len && memcmp(r, data, len) == 0) printf("  PASS  GET article 读出内容与文件完全一致\n");
    else { printf("  FAIL  GET article 长度 %ld，期望 %ld\n", rlen, len); g_fail++; }
    free(r);
    free(data);
}

/* ---------------- mode 3：大 key / 大 value ---------------- */

static void bigvalue_testcase(int fd) {
    const char *prefix[] = { "", "R", "H", "S" };
    const char *names[]  = { "array", "rbtree", "hash", "skiptable" };
    size_t sizes[] = { 1024, 64 * 1024, 1024 * 1024, 10 * 1024 * 1024 };
    char c_set[16], c_get[16], c_del[16];

    for (int e = 0; e < 4; e++) {
        printf("[%s]\n", names[e]);
        sprintf(c_set, "%sSET", prefix[e]);
        sprintf(c_get, "%sGET", prefix[e]);
        sprintf(c_del, "%sDEL", prefix[e]);

        for (int s = 0; s < 4; s++) {
            size_t n = sizes[s];
            char *value = malloc(n + 1);
            for (size_t i = 0; i < n; i++) value[i] = 'a' + (i * 7 + s) % 26;   // 可打印字符，便于肉眼检查
            value[n] = '\0';

            const char *argv[] = { c_set, "bigvalue", value };
            size_t argl[] = { strlen(c_set), 8, n };
            size_t req_len;
            char *req = build_cmd(3, argv, argl, &req_len);

            struct timeval t0, t1;
            gettimeofday(&t0, NULL);
            send_all(fd, req, req_len);
            char *r = recv_reply(fd, NULL);
            int set_ok = r && strcmp(r, "+OK\r\n") == 0;
            free(r);
            free(req);

            send_cmd(fd, 2, (const char *[]){ c_get, "bigvalue" });
            long rlen;
            r = recv_reply(fd, &rlen);
            gettimeofday(&t1, NULL);
            int get_ok = r && rlen == (long)n && memcmp(r, value, n) == 0;
            free(r);

            printf("  %s  value %8zu 字节  写入+读出 %d ms\n",
                   (set_ok && get_ok) ? "PASS" : "FAIL", n, (int)TIME_SUB_MS(t1, t0));
            if (!(set_ok && get_ok)) g_fail++;
            free(value);
        }

        // 大 key：64KB 的 key
        size_t kn = 64 * 1024;
        char *bigkey = malloc(kn + 1);
        memset(bigkey, 'k', kn);
        bigkey[kn] = '\0';
        check(fd, "SET 64KB 大 key", "+OK\r\n", 3, (const char *[]){ c_set, bigkey, "small" });
        check(fd, "GET 64KB 大 key", "small",   2, (const char *[]){ c_get, bigkey });
        check(fd, "DEL 64KB 大 key", ":1\r\n",  2, (const char *[]){ c_del, bigkey });
        check(fd, "清理 bigvalue",   ":1\r\n",  2, (const char *[]){ c_del, "bigvalue" });
        free(bigkey);
    }
}

int main(int argc, char *argv[]) {
    if (argc != 4) {
        printf("usage: %s <ip> <port> <mode>\n", argv[0]);
        printf("  mode 0: 10w QPS   1: 功能测试   2: 长文章   3: 大key大value\n");
        return -1;
    }
    int fd = connect_tcpserver(argv[1], atoi(argv[2]));
    int mode = atoi(argv[3]);

    if (mode == 0) {
        qps_testcase_10w(fd, "SET",  "array");
        qps_testcase_10w(fd, "RSET", "rbtree");
        qps_testcase_10w(fd, "HSET", "hash");
        qps_testcase_10w(fd, "SSET", "skiptable");
    } else if (mode == 1) {
        function_testcase(fd);
    } else if (mode == 2) {
        article_testcase(fd);
    } else {
        bigvalue_testcase(fd);
    }

    if (mode != 0) printf("\n%s：失败 %d 项\n", g_fail ? "有失败" : "全部通过", g_fail);
    close(fd);
    return g_fail ? 1 : 0;
}
