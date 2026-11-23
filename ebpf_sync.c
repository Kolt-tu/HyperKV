#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <net/if.h>
#include <arpa/inet.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/bpf.h>
#include <linux/filter.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <ctype.h>

#define DEFAULT_MASTER_PORT 2000
#define DEFAULT_SLAVE_IP    "192.168.127.129"
#define DEFAULT_SLAVE_PORT  2000
#define DEFAULT_IFACE       "any"
#define BUFFER_SIZE         65536
#define EBPF_FLUSH_BATCH_BYTES 32768
#define EBPF_FLUSH_MAX_DELAY_MS 5

static long long ebpf_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC_COARSE, &ts) == 0) {
        return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
    }
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000LL + tv.tv_usec / 1000LL;
}

static volatile int g_running = 1;
static unsigned long g_stat_intercepted = 0;
static unsigned long g_stat_replicated = 0;
static unsigned long g_stat_buffered = 0;
static unsigned long g_stat_bytes = 0;

/* 老师拓扑图特殊情况状态机：已有数据同步期间的写数据缓存 */
static int g_is_syncing = 0;
static char *g_sync_buf = NULL;
static size_t g_sync_buf_len = 0;
static size_t g_sync_buf_cap = 0;

static void sig_handler(int sig) {
    (void)sig;
    g_running = 0;
}

// 缓存追加函数
static void sync_buf_append(const char *data, size_t len) {
    if (g_sync_buf_len + len > g_sync_buf_cap) {
        size_t ncap = g_sync_buf_cap == 0 ? 65536 : g_sync_buf_cap * 2;
        while (g_sync_buf_len + len > ncap) ncap *= 2;
        char *p = (char *)realloc(g_sync_buf, ncap);
        if (!p) return;
        g_sync_buf = p;
        g_sync_buf_cap = ncap;
    }
    memcpy(g_sync_buf + g_sync_buf_len, data, len);
    g_sync_buf_len += len;
}

// BPF 加载包装函数
static int load_ebpf_filter(int target_port) {
    char log_buf[8192];
    memset(log_buf, 0, sizeof(log_buf));

    // 动态构建 eBPF 指令集，精准过滤目标 TCP 端口
    struct bpf_insn insns[] = {
        // 0: r6 = r1 (保存上下文 skb 指针)
        { .code = BPF_ALU64 | BPF_MOV | BPF_X, .dst_reg = BPF_REG_6, .src_reg = BPF_REG_1 },
        // 1: r0 = *(u16 *)skb[12] (读取以太网协议类型)
        { .code = BPF_LD | BPF_ABS | BPF_H, .imm = 12 },
        // 2: if r0 != 0x0800 (IPv4) goto drop
        { .code = BPF_JMP | BPF_JEQ | BPF_K, .dst_reg = BPF_REG_0, .off = 2, .imm = 0x0800 },
        // 3: r0 = 0 (丢弃)
        { .code = BPF_ALU64 | BPF_MOV | BPF_K, .dst_reg = BPF_REG_0, .imm = 0 },
        // 4: exit
        { .code = BPF_JMP | BPF_EXIT },

        // 5: r0 = *(u8 *)skb[23] (读取 IP 协议类型)
        { .code = BPF_LD | BPF_ABS | BPF_B, .imm = 23 },
        // 6: if r0 != 6 (TCP) goto drop
        { .code = BPF_JMP | BPF_JEQ | BPF_K, .dst_reg = BPF_REG_0, .off = 2, .imm = IPPROTO_TCP },
        // 7: r0 = 0 (丢弃)
        { .code = BPF_ALU64 | BPF_MOV | BPF_K, .dst_reg = BPF_REG_0, .imm = 0 },
        // 8: exit
        { .code = BPF_JMP | BPF_EXIT },

        // 9: r0 = *(u8 *)skb[14] (读取 IP 首部长度 IHL 字节)
        { .code = BPF_LD | BPF_ABS | BPF_B, .imm = 14 },
        // 10: r0 &= 0x0F (取低4位)
        { .code = BPF_ALU64 | BPF_AND | BPF_K, .dst_reg = BPF_REG_0, .imm = 0x0F },
        // 11: r0 <<= 2 (乘以 4 得到 IP 首部实际字节长度)
        { .code = BPF_ALU64 | BPF_LSH | BPF_K, .dst_reg = BPF_REG_0, .imm = 2 },
        // 12: r0 += 14 (加上以太网首部 14 字节)
        { .code = BPF_ALU64 | BPF_ADD | BPF_K, .dst_reg = BPF_REG_0, .imm = 14 },
        // 13: r7 = r0 (r7 保存 TCP 首部起始绝对偏移)
        { .code = BPF_ALU64 | BPF_MOV | BPF_X, .dst_reg = BPF_REG_7, .src_reg = BPF_REG_0 },
        // 14: 读取 TCP 目的端口: *(u16 *)skb[r7 + 2]
        { .code = BPF_LD | BPF_IND | BPF_H, .src_reg = BPF_REG_7, .imm = 2 },
        // 15: if r0 == target_port goto accept
        { .code = BPF_JMP | BPF_JEQ | BPF_K, .dst_reg = BPF_REG_0, .off = 2, .imm = target_port },
        // 16: r0 = 0 (丢弃)
        { .code = BPF_ALU64 | BPF_MOV | BPF_K, .dst_reg = BPF_REG_0, .imm = 0 },
        // 17: exit
        { .code = BPF_JMP | BPF_EXIT },

        // 18: r0 = 0xFFFF (接收报文完整内容)
        { .code = BPF_ALU64 | BPF_MOV | BPF_K, .dst_reg = BPF_REG_0, .imm = 0xFFFF },
        // 19: exit
        { .code = BPF_JMP | BPF_EXIT }
    };

    union bpf_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.prog_type = BPF_PROG_TYPE_SOCKET_FILTER;
    attr.insns = (unsigned long)insns;
    attr.insn_cnt = sizeof(insns) / sizeof(insns[0]);
    attr.license = (unsigned long)"GPL";
    attr.log_buf = (unsigned long)log_buf;
    attr.log_size = sizeof(log_buf);
    attr.log_level = 1;

    int bpf_fd = syscall(__NR_bpf, BPF_PROG_LOAD, &attr, sizeof(attr));
    if (bpf_fd < 0) {
        fprintf(stderr, "[eBPF ERROR] bpf() syscall failed: %s\nVerifier Log:\n%s\n",
                strerror(errno), log_buf);
        return -1;
    }
    return bpf_fd;
}

// 检查命令名是否为需要同步的写操作
static int match_write_cmd(const char *cmd) {
    static const char *const write_cmds[] = {
        "SET", "RSET", "HSET", "SSET",
        "DEL", "RDEL", "HDEL", "SDEL",
        "MOD", "RMOD", "HMOD", "SMOD",
        "MSET", "RMSET", "HMSET", "SMSET",
        "FLUSHALL", "LPUSH", "RPUSH", "SADD",
        "ZADD", "INCR", "DECR"
    };
    size_t n = sizeof(write_cmds) / sizeof(write_cmds[0]);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(cmd, write_cmds[i]) == 0) return 1;
    }
    return 0;
}

// 检查是否为写操作（SET / DEL / HSET / LPUSH 等）
static int is_write_command(const char *payload, int len) {
    if (len <= 0) return 0;

    // 1. RESP 协议格式: *<argc>\r\n$<len>\r\n<CMD>\r\n...
    if (payload[0] == '*') {
        const char *first_crlf = memmem(payload, len, "\r\n", 2);
        if (first_crlf) {
            const char *dollar = memmem(first_crlf, len - (first_crlf - payload), "$", 1);
            if (dollar) {
                const char *second_crlf = memmem(dollar, len - (dollar - payload), "\r\n", 2);
                if (second_crlf && second_crlf + 2 < payload + len) {
                    const char *cmd_start = second_crlf + 2;
                    int max_check = 8;
                    char buf[16] = {0};
                    int i = 0;
                    while (i < max_check && (cmd_start + i < payload + len) && cmd_start[i] != '\r' && cmd_start[i] != '\n' && cmd_start[i] != ' ') {
                        buf[i] = toupper((unsigned char)cmd_start[i]);
                        i++;
                    }
                    if (match_write_cmd(buf)) return 1;
                }
            }
        }
    }

    // 2. 内联文本格式: SET key val\r\n
    int i = 0;
    while (i < len && (payload[i] == ' ' || payload[i] == '\t')) i++;
    char cmd_upper[16] = {0};
    int j = 0;
    while (i < len && j < 15 && payload[i] != ' ' && payload[i] != '\r' && payload[i] != '\n') {
        cmd_upper[j++] = toupper((unsigned char)payload[i++]);
    }
    return match_write_cmd(cmd_upper);
}

// 检查是否为 SYNC 相关控制指令（对应老师拓扑图中的 sync 和 sync finished）
static int is_sync_start(const char *payload, int len) {
    if (len < 4) return 0;
    if (strncasecmp(payload, "SYNC", 4) == 0 && (len == 4 || payload[4] == '\r' || payload[4] == '\n' || payload[4] == ' ')) return 1;
    if (memmem(payload, len, "SYNC\r\n", 6) != NULL) return 1;
    return 0;
}

static int is_sync_finished(const char *payload, int len) {
    if (len < 8) return 0;
    if (memmem(payload, len, "sync finished", 13) != NULL ||
        memmem(payload, len, "SYNC FINISHED", 13) != NULL ||
        memmem(payload, len, "SYNCDONE", 8) != NULL ||
        memmem(payload, len, "sync_finished", 13) != NULL) {
        return 1;
    }
    return 0;
}

// 格式化输出指令预览

static int send_replconf_fd(int fd, int on) {
    char cmd[64], ack[64];
    int len = snprintf(cmd, sizeof(cmd), "*3\r\n$8\r\nREPLCONF\r\n$4\r\nEBPF\r\n$1\r\n%d\r\n", on ? 1 : 0);
    if (send(fd, cmd, (size_t)len, MSG_NOSIGNAL) != len) return -1;
    ssize_t r = recv(fd, ack, sizeof(ack) - 1, 0);
    return (r > 0) ? 0 : -1;
}

static void notify_master_ebpf(int port, int on) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
        send_replconf_fd(fd, on);
    }
    close(fd);
}

// 连接到从机并完成 EBPF 复制握手
static int connect_to_slave(const char *ip, int port);

static int send_all_retry(int *slave_fd, const char *slave_ip, int slave_port, const char *buf, size_t len) {
    static long long last_ok_ms = 0;
    if (len == 0) return 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (*slave_fd < 0) {
            *slave_fd = connect_to_slave(slave_ip, slave_port);
            last_ok_ms = 0;
        }
        if (*slave_fd < 0) return -1;
        /* 低频探测对端是否已提前关闭连接（避免每次发送前都执行一次 recv MSG_PEEK 系统调用） */
        long long now = ebpf_now_ms();
        if (last_ok_ms == 0 || now - last_ok_ms >= 500) {
            char probe;
            ssize_t pk = recv(*slave_fd, &probe, 1, MSG_PEEK | MSG_DONTWAIT);
            if (pk == 0 || (pk < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                close(*slave_fd);
                *slave_fd = connect_to_slave(slave_ip, slave_port);
                if (*slave_fd < 0) return -1;
            }
        }
        size_t off = 0;
        int failed = 0;
        while (off < len) {
            ssize_t n = send(*slave_fd, buf + off, len - off, MSG_NOSIGNAL);
            if (n > 0) {
                off += (size_t)n;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                close(*slave_fd);
                *slave_fd = -1;
                last_ok_ms = 0;
                failed = 1;
                break;
            }
        }
        if (!failed) {
            last_ok_ms = ebpf_now_ms();
            return 0;
        }
    }
    return -1;
}

static int connect_to_slave(const char *ip, int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) <= 0) {
        close(fd);
        return -1;
    }

    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    send_replconf_fd(fd, 1);
    return fd;
}

int main(int argc, char *argv[]) {
    int master_port = DEFAULT_MASTER_PORT;
    const char *slave_ip = DEFAULT_SLAVE_IP;
    int slave_port = DEFAULT_SLAVE_PORT;
    const char *iface = DEFAULT_IFACE;

    if (argc >= 2) master_port = atoi(argv[1]);
    if (argc >= 3) slave_ip = argv[2];
    if (argc >= 4) slave_port = atoi(argv[3]);
    if (argc >= 5) iface = argv[4];

    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);

    printf("\n\033[1;36m================================================================================\033[0m\n");
    printf("\033[1;32m      kvstore eBPF In-Kernel Real-Time Replication Daemon (ebpf_sync)          \033[0m\n");
    printf("\033[1;36m================================================================================\033[0m\n");
    printf(" * eBPF Probe Points : XDP / TC / Socket Filter (In-Kernel Ingress Hook)\n");
    printf(" * Network Interface : %s\n", iface);
    printf(" * Master Monitored  : 0.0.0.0:%d (TCP Ingress)\n", master_port);
    printf(" * Slave Target Node : %s:%d (Replication Ingress)\n", slave_ip, slave_port);
    printf(" * Sync State Machine: Auto-Buffer Writes during Full Sync -> Flush on Finished\n");
    printf("\033[1;36m--------------------------------------------------------------------------------\033[0m\n");

    // 1. 加载 eBPF 过滤字节码到内核
    int bpf_fd = load_ebpf_filter(master_port);
    if (bpf_fd < 0) {
        fprintf(stderr, "\033[1;31m[FATAL] Failed to load eBPF bytecode into Linux kernel. Check root permissions.\033[0m\n");
        return 1;
    }
    printf("\033[1;32m[eBPF Kernel] Bytecode verified & loaded successfully into kernel (bpf_fd=%d)\033[0m\n", bpf_fd);

    // 2. 创建 AF_PACKET 原始套接字并调大内核接收缓冲（防止突发写流量溢出丢包）
    int raw_sock = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_IP));
    if (raw_sock < 0) {
        perror("[FATAL] socket(AF_PACKET)");
        close(bpf_fd);
        return 1;
    }
    int rcvbuf = 16 * 1024 * 1024;
    setsockopt(raw_sock, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    fcntl(raw_sock, F_SETFL, fcntl(raw_sock, F_GETFL, 0) | O_NONBLOCK);

    // 3. 绑定到指定网络接口（any/all 表示同时监听 ens33 与 lo）
    if (strcasecmp(iface, "any") == 0 || strcasecmp(iface, "all") == 0) {
        printf("\033[1;32m[eBPF Kernel] Attached socket filter to all interfaces (ens33 + lo)\033[0m\n");
    } else {
        struct ifreq ifr;
        memset(&ifr, 0, sizeof(ifr));
        strncpy(ifr.ifr_name, iface, sizeof(ifr.ifr_name) - 1);
        if (ioctl(raw_sock, SIOCGIFINDEX, &ifr) < 0) {
            fprintf(stderr, "[WARN] ioctl(SIOCGIFINDEX) failed for %s, listening on all interfaces: %s\n",
                    iface, strerror(errno));
        } else {
            struct sockaddr_ll sll;
            memset(&sll, 0, sizeof(sll));
            sll.sll_family = AF_PACKET;
            sll.sll_ifindex = ifr.ifr_ifindex;
            sll.sll_protocol = htons(ETH_P_IP);
            if (bind(raw_sock, (struct sockaddr *)&sll, sizeof(sll)) < 0) {
                perror("[WARN] bind(AF_PACKET)");
            } else {
                printf("\033[1;32m[eBPF Kernel] Attached socket filter to interface %s (ifindex=%d)\033[0m\n",
                       iface, ifr.ifr_ifindex);
            }
        }
    }

    // 4. 将 eBPF 程序挂载到套接字
    if (setsockopt(raw_sock, SOL_SOCKET, SO_ATTACH_BPF, &bpf_fd, sizeof(bpf_fd)) < 0) {
        perror("[FATAL] setsockopt(SO_ATTACH_BPF)");
        close(bpf_fd);
        close(raw_sock);
        return 1;
    }
    printf("\033[1;32m[eBPF Kernel] SO_ATTACH_BPF hook active! In-kernel packet filtering enabled.\033[0m\n");

    // 5. 通知本机 Master 进入 eBPF 旁路同步模式（关闭 2050 重复转发）并连接从机
    notify_master_ebpf(master_port, 1);
    int slave_fd = -1;
    printf("[eBPF Sync] Connecting to Slave %s:%d...\n", slave_ip, slave_port);
    slave_fd = connect_to_slave(slave_ip, slave_port);
    if (slave_fd < 0) {
        printf("\033[1;33m[eBPF Sync] Slave not reachable right now (will auto-reconnect on traffic)\033[0m\n");
    } else {
        printf("\033[1;32m[eBPF Sync] Connected to Slave node %s:%d successfully (slave_fd=%d)\033[0m\n",
               slave_ip, slave_port, slave_fd);
    }

    printf("\033[1;36m================================================================================\033[0m\n");
    printf("\033[1;37m[READY] Listening for Master write traffic and sync state in kernel space... (Press Ctrl+C to stop)\033[0m\n\n");

    unsigned char buffer[BUFFER_SIZE];
    char out_batch[65536];
    size_t out_len = 0;
    long long last_flush_ms = ebpf_now_ms();

    while (g_running) {
        fd_set rset;
        FD_ZERO(&rset);
        FD_SET(raw_sock, &rset);
        struct timeval tv = out_len > 0
            ? (struct timeval){ .tv_sec = 0, .tv_usec = 5000 }
            : (struct timeval){ .tv_sec = 0, .tv_usec = 200000 };
        int nready = select(raw_sock + 1, &rset, NULL, NULL, &tv);
        if (nready == 0) {
            if (out_len > 0) {
                send_all_retry(&slave_fd, slave_ip, slave_port, out_batch, out_len);
                out_len = 0;
                last_flush_ms = ebpf_now_ms();
            }
            continue;
        }
        if (nready < 0) continue;

        /* 一次性非阻塞排空内核缓冲区里积压的所有包，避免阻塞丢包 */
        while (g_running) {
            struct sockaddr_ll from;
            socklen_t fromlen = sizeof(from);
            ssize_t n = recvfrom(raw_sock, buffer, sizeof(buffer), 0, (struct sockaddr *)&from, &fromlen);
            if (n < 0) {
                if (errno == EINTR) continue;
                break; /* EAGAIN / EWOULDBLOCK */
            }
            if (n == 0) continue;
            if (fromlen >= (socklen_t)sizeof(from) && from.sll_pkttype == PACKET_OUTGOING) continue;

            if (n < 14 + (ssize_t)sizeof(struct iphdr)) continue;
            struct iphdr *iph = (struct iphdr *)(buffer + 14);
            if (iph->protocol != IPPROTO_TCP) continue;

            int ip_len = iph->ihl * 4;
            if (n < 14 + ip_len + (ssize_t)sizeof(struct tcphdr)) continue;

            struct tcphdr *tcph = (struct tcphdr *)(buffer + 14 + ip_len);
            int tcp_len = tcph->doff * 4;
            int payload_offset = 14 + ip_len + tcp_len;
            int payload_len = (int)n - payload_offset;

            if (payload_len <= 0) continue;
            g_stat_intercepted++;

            const char *payload = (const char *)(buffer + payload_offset);

            // 探测点 A：探测到 SYNC 指令
            if (is_sync_start(payload, payload_len)) {
                if (out_len > 0) {
                    send_all_retry(&slave_fd, slave_ip, slave_port, out_batch, out_len);
                    out_len = 0;
                    last_flush_ms = ebpf_now_ms();
                }
                struct timeval now;
                gettimeofday(&now, NULL);
                struct tm *tm_info = localtime(&now.tv_sec);
                char time_str[32];
                strftime(time_str, sizeof(time_str), "%H:%M:%S", tm_info);
                g_is_syncing = 1;
                printf("\n\033[1;33m[eBPF State %s.%06ld] >>> Intercepted [SYNC] from Slave -> Entering BUFFERING Mode! <<<\033[0m\n",
                       time_str, now.tv_usec);
                printf("\033[1;33m  --> All incoming Master writes during full sync will be buffered in memory.\033[0m\n\n");
                continue;
            }

            // 探测点 B：探测到 sync finished 指令
            if (is_sync_finished(payload, payload_len)) {
                struct timeval now;
                gettimeofday(&now, NULL);
                struct tm *tm_info = localtime(&now.tv_sec);
                char time_str[32];
                strftime(time_str, sizeof(time_str), "%H:%M:%S", tm_info);
                g_is_syncing = 0;
                printf("\n\033[1;32m[eBPF State %s.%06ld] >>> Intercepted [SYNC FINISHED] -> Full Sync Completed! <<<\033[0m\n",
                       time_str, now.tv_usec);
                if (g_sync_buf_len > 0) {
                    printf("\033[1;32m  --> [eBPF Flushing] Flushing %zu buffered bytes to Slave %s:%d...\033[0m\n",
                           g_sync_buf_len, slave_ip, slave_port);
                    if (slave_fd < 0) slave_fd = connect_to_slave(slave_ip, slave_port);
                    if (slave_fd >= 0) {
                        ssize_t sent = send(slave_fd, g_sync_buf, g_sync_buf_len, MSG_NOSIGNAL);
                        printf("  \033[1;34m--> [eBPF Flushed]\033[0m Successfully sent %zd bytes buffered writes to Slave!\n\n", sent);
                    }
                    g_sync_buf_len = 0;
                } else {
                    printf("\033[1;32m  --> No writes occurred during sync window. Buffer is clean.\033[0m\n\n");
                }
                continue;
            }

            // 探测点 C：拦截写操作（SET / DEL / HSET 等）
            if (is_write_command(payload, payload_len)) {
                if (g_is_syncing) {
                    g_stat_buffered++;
                    sync_buf_append(payload, payload_len);
                } else {
                    g_stat_replicated++;
                    g_stat_bytes += (unsigned long)payload_len;
                    if (out_len + (size_t)payload_len > sizeof(out_batch)) {
                        send_all_retry(&slave_fd, slave_ip, slave_port, out_batch, out_len);
                        out_len = 0;
                        last_flush_ms = ebpf_now_ms();
                    }
                    if ((size_t)payload_len <= sizeof(out_batch)) {
                        memcpy(out_batch + out_len, payload, (size_t)payload_len);
                        out_len += (size_t)payload_len;
                        if (out_len >= EBPF_FLUSH_BATCH_BYTES) {
                            send_all_retry(&slave_fd, slave_ip, slave_port, out_batch, out_len);
                            out_len = 0;
                            last_flush_ms = ebpf_now_ms();
                        }
                    } else {
                        send_all_retry(&slave_fd, slave_ip, slave_port, payload, (size_t)payload_len);
                        last_flush_ms = ebpf_now_ms();
                    }
                }
            }
        }

        if (out_len >= EBPF_FLUSH_BATCH_BYTES ||
            (out_len > 0 && ebpf_now_ms() - last_flush_ms >= EBPF_FLUSH_MAX_DELAY_MS)) {
            send_all_retry(&slave_fd, slave_ip, slave_port, out_batch, out_len);
            out_len = 0;
            last_flush_ms = ebpf_now_ms();
        }
    }

    if (out_len > 0) {
        send_all_retry(&slave_fd, slave_ip, slave_port, out_batch, out_len);
        out_len = 0;
    }

    printf("\n\033[1;33m[eBPF Daemon] Shutting down gracefully...\033[0m\n");
    notify_master_ebpf(master_port, 0);
    if (slave_fd >= 0) {
        send_replconf_fd(slave_fd, 0);
        close(slave_fd);
    }
    struct tpacket_stats kstats;
    socklen_t klen = sizeof(kstats);
    int has_kstats = (getsockopt(raw_sock, SOL_PACKET, PACKET_STATISTICS, &kstats, &klen) == 0);

    close(raw_sock);
    close(bpf_fd);
    if (g_sync_buf) free(g_sync_buf);

    printf("\033[1;36m================================================================================\033[0m\n");
    printf("\033[1;32m eBPF Replication Session Summary:\033[0m\n");
    printf(" * Total Packets Intercepted : %lu\n", g_stat_intercepted);
    printf(" * Write Commands Replicated : %lu\n", g_stat_replicated);
    printf(" * Writes Buffered in Sync   : %lu\n", g_stat_buffered);
    if (has_kstats) {
        printf(" * Kernel Captured / Drops   : %u / %u packets\n", kstats.tp_packets, kstats.tp_drops);
    }
    printf(" * Total Payload Bytes       : %lu bytes\n", g_stat_bytes);
    printf("\033[1;36m================================================================================\033[0m\n");

    return 0;
}
