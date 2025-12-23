#include "masterserver.h"

// 处理从机的初始同步请求（发送日志）
static void *handle_slave_sync(void *arg) {
    int slave_fd = *(int *)arg;
    free(arg);  // 释放传参的内存

    // 读取从机的SYNC请求
    char buf[1024] = {0};
    ssize_t n = recv(slave_fd, buf, sizeof(buf) - 1, 0);
    if (n <= 0 || strncmp(buf, "SYNC\r\n", 6) != 0) {
        printf("Invalid sync request from slave (received: %s)\n", buf);
        close(slave_fd);
        return NULL;
    }
    printf("Received SYNC request from slave, sending journal...\n");

    // 发送日志文件给从机
    FILE *fp = fopen("journal.txt", "r");
    if (!fp) {
        perror("open journal.txt for sync");
        // 向从机发送错误标识
        send(slave_fd, "ERROR: journal not found\r\n", 26, 0);
        close(slave_fd);
        return NULL;
    }

    // //获取日志文件大小并发送（可选，方便从机校验）
    // fseek(fp, 0, SEEK_END);
    // long file_size = ftell(fp);
    // fseek(fp, 0, SEEK_SET);
    // char size_buf[64] = {0};
       
    // snprintf(size_buf, sizeof(size_buf), "SNAPSHOT_SIZE: %ld\r\n", file_size);
    // send(slave_fd, size_buf, strlen(size_buf), 0);
    // // 按块读取日志并发送（比按行更高效）
    // char line[1024];
    // while (fgets(line, sizeof(line), fp)) {
    //     ssize_t sent = send(slave_fd, line, strlen(line), 0);
    //     if (sent <= 0) {
    //         perror("send journal to slave failed");
    //         break;
    //     }
    // }
    size_t read_len;
    while ((read_len = fread(buf, 1, sizeof(buf), fp)) > 0) {
    ssize_t sent = send(slave_fd, buf, read_len, 0);
    if (sent <= 0) {
        perror("send journal failed");
        break;
    }
    }
    fclose(fp);
    printf("journal sent to slave successfully\n");

    // 同步完成后，该连接保留用于后续实时命令广播
    // 需将有效连接加入从机列表
    pthread_mutex_lock(&slave_mutex);
    if (slave_count < MAX_SLAVES) {
        // 找到第一个空位置
        int i;
        for (i = 0; i < MAX_SLAVES; i++) {
            if (slaves[i].sockfd == 0) break;
        }
        slaves[i].sockfd = slave_fd;
        // 这里可以补充从机地址（若需要）
        slave_count++;
        printf("Slave added to sync list (total slaves: %d)\n", slave_count);
    } else {
        printf("Max slaves reached, close slave connection after sync\n");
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
        perror("slave listener socket create failed");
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
        perror("slave listener bind failed");
        close(server_fd);
        return NULL;
    }

    if (listen(server_fd, 5) < 0) {
        perror("slave listener listen failed");
        close(server_fd);
        return NULL;
    }
    printf("Master listening for slaves on port %d\n", port);

    // 循环接受从机连接
    while (1) {
        struct sockaddr_in slave_addr;
        socklen_t len = sizeof(slave_addr);
        int slave_fd = accept(server_fd, (struct sockaddr *)&slave_addr, &len);
        if (slave_fd < 0) {
            perror("accept slave failed");
            continue;
        }
        printf("New slave connected: %s:%d\n", inet_ntoa(slave_addr.sin_addr), ntohs(slave_addr.sin_port));
 
        // 关键：创建线程处理从机的同步请求
        pthread_t sync_thread;
        int *fd_ptr = malloc(sizeof(int));
        *fd_ptr = slave_fd;
        if (pthread_create(&sync_thread, NULL, handle_slave_sync, fd_ptr) != 0) {
            perror("create slave sync thread failed");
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

        // 发送完整的 RESP 格式命令（无需额外拼接，从机直接解析）
        ssize_t sent = send(sockfd, resp_cmd, resp_len, 0);
        if (sent <= 0) {
            printf("Slave %d disconnected, removing...\n", i);
            close(sockfd);
            slaves[i].sockfd = 0;
            slave_count--;
        } else {
            printf("Broadcast RESP command to slave %d (len: %zd)\n", i, sent);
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
        perror("create slave listener thread failed");
        free(port_ptr);
        exit(1);
    }
    pthread_detach(tid);  // 分离线程，自动回收资源
}

// 主函数示例
// int main() {
//     // 初始化从机监听（端口6380）
//     master_init(6380);

//     // 模拟主机执行命令（测试广播）
//     sleep(2);  // 等待从机连接
//     journal_append("SET", "name", "test");
//     journal_append("SET", "age", "20");

//     // 保持主机运行
//     while (1) {
//         sleep(1);
//     }

//     return 0;
// }