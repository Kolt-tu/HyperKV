// 连接主机
int connect_to_master(int master_port) {
    int sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sockfd < 0) {
        perror("socket create failed");
        return -1;
    }

    struct sockaddr_in master_addr;
    memset(&master_addr, 0, sizeof(master_addr));
    master_addr.sin_family = AF_INET;
    master_addr.sin_port = htons(master_port);
    if (inet_pton(AF_INET, MASTER_IP, &master_addr.sin_addr) <= 0) {
        perror("invalid master IP");
        close(sockfd);
        return -1;
    }

    // 连接主机
    if (connect(sockfd, (struct sockaddr*)&master_addr, sizeof(master_addr)) < 0) {
        perror("connect to master failed");
        close(sockfd);
        return -1;
    }
    printf("Connected to master at %s:%d\n", MASTER_IP, master_port);
    return sockfd;
}

// 初始同步：从主机加载快照或日志（复用主机的LOAD逻辑）
int initial_sync(int sockfd) {
    // 向主机发送同步请求（例如请求发送快照）
    const char* sync_req = "SYNC\r\n";
    if (send(sockfd, sync_req, strlen(sync_req), 0) < 0) {
        perror("send sync request failed");
        return -1;
    }

    // 接收主机的快照数据（简化逻辑：假设主机返回快照内容）
    char buf[BUF_SIZE] = {0};
    ssize_t n = recv(sockfd, buf, BUF_SIZE-1, 0);
    if (n <= 0) {
        perror("recv snapshot failed");
        return -1;
    }
    buf[n] = '\0';

    // 将快照数据写入本地文件并加载（复用主机的per_load_snapshot）
    FILE* fp = fopen("slave_snapshot.txt", "w");
    if (!fp) {
        perror("create slave snapshot file failed");
        return -1;
    }
    fwrite(buf, 1, n, fp);
    fclose(fp);

    // 加载快照到本地KV存储
    if (per_load_snapshot() != 0) {
        fprintf(stderr, "initial sync load snapshot failed\n");
        return -1;
    }
    printf("Initial sync completed\n");
    return 0;
}

// 实时同步：接收主机的操作命令并执行（复用主机的协议解析和执行逻辑）
void realtime_sync(int sockfd) {
    char recv_buf[BUF_SIZE] = {0};
    char response[BUF_SIZE] = {0};  // 从机执行结果（可忽略或返回给主机）

    while (1) {
        // 接收主机发送的命令（RESP协议格式，与客户端请求一致）
        ssize_t n = recv(sockfd, recv_buf, BUF_SIZE-1, 0);
        if (n <= 0) {
            perror("recv from master failed (reconnecting...)");
            sleep(1);
            break;  // 断开连接，触发重连
        }
        recv_buf[n] = '\0';

        // 解析并执行命令（复用主机的kvs_protocol逻辑）
        // 从机只需要执行命令，不需要返回给客户端，故response可忽略
        kvs_protocol(recv_buf, n, response);
        printf("Executed command: %s, Result: %s", recv_buf, response);
    }
}
