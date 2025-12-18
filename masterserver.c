#include "masterserver.h"

void *send_file_thread(void *arg) {
    SendFileArgs *args = (SendFileArgs*)arg;
    int slave_fd = args->slave_fd;
    struct sockaddr_in slave_addr = args->slave_addr;
    FileMeta file_meta = args->file_meta;
    free(args); 

    char buf[BUF_SIZE];
    ssize_t read_len, send_len;
    off_t sent_size = 0;

    if (slave_fd == -1) {
        fprintf(stderr, "【发送线程】无效的slave_fd，退出\n");
        pthread_exit(NULL);
    }

    printf("【主节点】从节点 %s:%d 已连接，立即开始发送文件...\n",
           inet_ntoa(slave_addr.sin_addr), ntohs(slave_addr.sin_port));

    file_meta.file_size = htonl(file_meta.file_size);
    send_len = send(slave_fd, &file_meta, sizeof(FileMeta), 0);
    if (send_len != sizeof(FileMeta)) {
        perror("【错误】发送文件元信息失败");
        close(slave_fd);
        pthread_exit(NULL);
    }

    int src_fd = open(MASTER_FILE, O_RDONLY);
    if (src_fd == -1) {
        perror("【错误】打开主文件失败");
        close(slave_fd);
        pthread_exit(NULL);
    }

    while ((read_len = read(src_fd, buf, BUF_SIZE)) > 0) {
        send_len = send(slave_fd, buf, read_len, 0);
        if (send_len == -1) {
            perror("【错误】发送文件数据失败");
            close(src_fd);
            close(slave_fd);
            pthread_exit(NULL);
        }
        sent_size += send_len;
        printf("【发送进度】%ld/%" PRIu32 " 字节\n", sent_size, ntohl(file_meta.file_size));
    }

    if (sent_size == ntohl(file_meta.file_size)) {
        printf("【完成】文件已成功发送至从节点 %s:%d\n",
               inet_ntoa(slave_addr.sin_addr), ntohs(slave_addr.sin_port));
    } else {
        printf("【警告】文件发送不完整！已发 %ld 字节，总大小 %" PRIu32 " 字节\n",
               sent_size, ntohl(file_meta.file_size));
    }

    close(src_fd);
    close(slave_fd);
    pthread_exit(NULL); 
}

void *accept_thread(void *arg) {
    int master_fd = *(int*)arg;
    FileMeta file_meta;
    struct stat file_stat;

    if (stat(MASTER_FILE, &file_stat) == -1) {
        perror("【accept线程】主文件不存在或无权限");
        close(master_fd);
        pthread_exit(NULL);
    }
    memset(&file_meta, 0, sizeof(FileMeta));
    strncpy(file_meta.filename, MASTER_FILE, sizeof(file_meta.filename)-1);
    file_meta.file_size = file_stat.st_size;

    while (1) {
        struct sockaddr_in slave_addr;
        socklen_t slave_addr_len = sizeof(slave_addr);
        
        int slave_fd = accept(master_fd, (struct sockaddr*)&slave_addr, &slave_addr_len);
        if (slave_fd == -1) {
            continue; 
        }
        SendFileArgs *args = (SendFileArgs*)malloc(sizeof(SendFileArgs));
        if (!args) {
            perror("【accept线程】分配参数内存失败");
            close(slave_fd);
            continue;
        }
        args->slave_fd = slave_fd;
        args->slave_addr = slave_addr;
        args->file_meta = file_meta;

        pthread_t send_tid;
        if (pthread_create(&send_tid, NULL, send_file_thread, args) != 0) {
            perror("【accept线程】创建发送文件线程失败");
            free(args);
            close(slave_fd);
            continue;
        }
        pthread_detach(send_tid); 
    }

    close(master_fd);
    pthread_exit(NULL);
}

int master_main() {
    int master_fd;
    struct sockaddr_in master_addr;

    master_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (master_fd == -1) {
        perror("【主线程】创建Socket失败");
        return -1;
    }

    memset(&master_addr, 0, sizeof(master_addr));
    master_addr.sin_family = AF_INET;
    master_addr.sin_addr.s_addr = inet_addr(LISTEN_IP);
    master_addr.sin_port = htons(LISTEN_PORT);

    if (bind(master_fd, (struct sockaddr*)&master_addr, sizeof(master_addr)) == -1) {
        perror("【主线程】绑定IP:端口失败");
        close(master_fd);
        return -1;
    }

    if (listen(master_fd, 5) == -1) {
        perror("【主线程】监听失败");
        close(master_fd);
        return -1;
    }
    //printf("【主线程】主节点已启动，监听 %s:%d\n", LISTEN_IP, LISTEN_PORT);

    pthread_t accept_tid;
    if (pthread_create(&accept_tid, NULL, accept_thread, &master_fd) != 0) {
        perror("【主线程】创建accept线程失败");
        close(master_fd);
        return -1;
    }
    pthread_detach(accept_tid); 
   // printf("【主线程】accept已移至子线程，主线程持续运行...\n");
    usleep(1);  // 延迟1微妙
    return 0;
}