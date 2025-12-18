#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <string.h>
#include <sys/stat.h>

#define MASTER_IP "192.168.134.130"    // 主节点IP（根据实际修改）
#define MASTER_PORT 2025              // 主节点监听端口
#define BUF_SIZE 4096
#define SLAVE_SAVE_PATH "./"     // 从节点文件保存路径（本地同步目录）

// 与主节点一致的文件元信息结构体
typedef struct {
    char filename[256];
    off_t file_size;
} FileMeta;

int main() {
    int slave_fd;
    struct sockaddr_in master_addr;
    FileMeta file_meta;
    char buf[BUF_SIZE];
    ssize_t recv_len, write_len;
    off_t recv_size = 0; // 已接收字节数

    // 1. 创建TCP Socket（从节点）
    slave_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (slave_fd == -1) {
        perror("socket failed");
        return -1;
    }

    // 2. 配置主节点地址，发起连接
    master_addr.sin_family = AF_INET;
    master_addr.sin_addr.s_addr = inet_addr(MASTER_IP);
    master_addr.sin_port = htons(MASTER_PORT);
    if (connect(slave_fd, (struct sockaddr*)&master_addr, sizeof(master_addr)) == -1) {
        perror("connect master failed");
        close(slave_fd);
        return -1;
    }
    printf("已连接主节点 %s:%d，等待同步文件...\n", MASTER_IP, MASTER_PORT);

    // 3. 第一步：接收文件元信息
    recv_len = recv(slave_fd, &file_meta, sizeof(FileMeta), 0);
    if (recv_len != sizeof(FileMeta)) {
        perror("recv file meta failed");
        close(slave_fd);
        return -1;
    }
    // 转换文件大小为本地字节序
    file_meta.file_size = ntohl(file_meta.file_size);
    printf("收到主节点同步指令：文件名=%s，文件大小=%ld 字节\n",
           file_meta.filename, file_meta.file_size);

    // 4. 第二步：拼接本地保存路径，创建/打开文件（覆盖原有文件，实现同步）
    char save_path[512];
    snprintf(save_path, sizeof(save_path), "%s%s", SLAVE_SAVE_PATH, file_meta.filename);
    int dest_fd = open(save_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (dest_fd == -1) {
        perror("open slave file failed");
        close(slave_fd);
        return -1;
    }

    // 5. 循环接收文件数据，写入本地
    while (recv_size < file_meta.file_size) {
        // 计算剩余接收长度（避免最后一次读取超过BUF_SIZE）
        ssize_t need_recv = (file_meta.file_size - recv_size) > BUF_SIZE ? BUF_SIZE : (file_meta.file_size - recv_size);
        recv_len = recv(slave_fd, buf, need_recv, 0);
        if (recv_len <= 0) {
            perror("recv file data failed");
            close(dest_fd);
            close(slave_fd);
            return -1;
        }

        // 写入本地文件
        write_len = write(dest_fd, buf, recv_len);
        if (write_len != recv_len) {
            perror("write slave file failed");
            close(dest_fd);
            close(slave_fd);
            return -1;
        }

        recv_size += recv_len;
        printf("已接收：%ld/%ld 字节\n", recv_size, file_meta.file_size);
    }

    // 6. 校验同步结果
    if (recv_size == file_meta.file_size) {
        printf("文件同步完成！本地保存路径：%s\n", save_path);
    } else {
        printf("错误：文件同步不完整！接收 %ld 字节，应接收 %ld 字节\n",
               recv_size, file_meta.file_size);
    }

    // 7. 释放资源
    close(dest_fd);
    close(slave_fd);
    return 0;
}