#include "masterserver.h"
#include "config.h"
#include "log.h"

// 处理从机的初始同步请求（发送日志）
static void *handle_slave_sync(void *arg) {
    int slave_fd = *(int *)arg;
    free(arg);  // 释放传参的内存

    // 读取从机的SYNC请求
    char buf[1024] = {0};
    ssize_t n = recv(slave_fd, buf, sizeof(buf) - 1, 0);
    if (n <= 0 || strncmp(buf, "SYNC\r\n", 6) != 0) {
        LOG_WARN("invalid sync request from slave (received: %.32s)", buf);
        close(slave_fd);
        return NULL;
    }
    LOG_INFO("received SYNC from slave, sending %s ...", g_config.journal_file);

    // 发送日志文件给从机
    FILE *fp = fopen(g_config.journal_file, "r");
    if (!fp) {
        LOG_ERROR("open %s for sync failed", g_config.journal_file);
        // 向从机发送错误标识
        send(slave_fd, "ERROR: journal not found\r\n", 26, 0);
        close(slave_fd);
        return NULL;
    }

    size_t read_len;
    while ((read_len = fread(buf, 1, sizeof(buf), fp)) > 0) {
    ssize_t sent = send(slave_fd, buf, read_len, 0);
    if (sent <= 0) {
        LOG_ERROR("send journal to slave failed");
        break;
    }
    }
    fclose(fp);
    LOG_INFO("journal sent to slave");


    pthread_mutex_lock(&slave_mutex);
    if (slave_count < MAX_SLAVES) {
        int i;
        for (i = 0; i < MAX_SLAVES; i++) {
            if (slaves[i].sockfd == 0) break;
        }
        slaves[i].sockfd = slave_fd;
        slave_count++;
        LOG_INFO("slave added (total slaves: %d)", slave_count);
    } else {
        LOG_WARN("max slaves (%d) reached, close slave connection", MAX_SLAVES);
        close(slave_fd);
    }
    pthread_mutex_unlock(&slave_mutex);

    return NULL;
}

// 主机监听从机连接的线程函数
static void *slave_listener_thread(void *arg) {
    int port = *(int *)arg;
    free(arg);  // 释放传参的内存

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) {
        LOG_ERROR("slave listener socket create failed");
        return NULL;
    }

    // 设置端口复用
    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        LOG_ERROR("slave listener bind port %d failed", port);
        close(server_fd);
        return NULL;
    }

    if (listen(server_fd, 5) < 0) {
        LOG_ERROR("slave listener listen failed");
        close(server_fd);
        return NULL;
    }
    LOG_INFO("master listening for slaves on port %d", port);

    // 循环接受从机连接
    while (1) {
        struct sockaddr_in slave_addr;
        socklen_t len = sizeof(slave_addr);
        int slave_fd = accept(server_fd, (struct sockaddr *)&slave_addr, &len);
        if (slave_fd < 0) {
            LOG_WARN("accept slave failed");
            continue;
        }
        LOG_INFO("new slave connected: %s:%d", inet_ntoa(slave_addr.sin_addr), ntohs(slave_addr.sin_port));
 
        // 关键：创建线程处理从机的同步请求
        pthread_t sync_thread;
        int *fd_ptr = malloc(sizeof(int));
        *fd_ptr = slave_fd;
        if (pthread_create(&sync_thread, NULL, handle_slave_sync, fd_ptr) != 0) {
            LOG_ERROR("create slave sync thread failed");
            free(fd_ptr);
            close(slave_fd);
            continue;
        }
        pthread_detach(sync_thread);  // 分离线程，自动回收资源
    }

    close(server_fd);
    return NULL;
}

// 向所有从机广播 RESP 格式命令
 void broadcast_to_slaves(const char *resp_cmd, int resp_len) {
    pthread_mutex_lock(&slave_mutex);
    for (int i = 0; i < MAX_SLAVES; i++) {
        int sockfd = slaves[i].sockfd;
        if (sockfd <= 0) continue;

        // 发送完整的 RESP 格式命令
        ssize_t sent = send(sockfd, resp_cmd, resp_len, 0);
        if (sent <= 0) {
            LOG_INFO("slave %d disconnected, removed", i);
            close(sockfd);
            slaves[i].sockfd = 0;
            slave_count--;
        } else {
            // 原来这里每条写命令都 printf 一次，严重拖慢 QPS；改为 DEBUG 级别，默认不输出
            LOG_DEBUG("broadcast to slave %d, %zd bytes", i, sent);
        }
    }
    pthread_mutex_unlock(&slave_mutex);
}

// 初始化主机的从机监听
void master_init(int slave_port) {
    pthread_t tid;
    int *port_ptr = malloc(sizeof(int));
    *port_ptr = slave_port;
    if (pthread_create(&tid, NULL, slave_listener_thread, port_ptr) != 0) {
        LOG_ERROR("create slave listener thread failed");
        free(port_ptr);
        exit(1);
    }
    pthread_detach(tid);  // 分离线程，自动回收资源
}
