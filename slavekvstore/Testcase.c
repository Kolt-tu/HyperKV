#include <stdio.h>
#include <stdlib.h>
#include <arpa/inet.h>
#include <string.h>   // 包含 strlen、strcmp、memset
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/time.h>
#include <unistd.h>
#define MAX_MSG_LENGTH 1024*16
#define MAX_BUF_SIZE   1024*16


#define TIME_SUB_MS(tv1, tv2) ((tv1.tv_sec-tv2.tv_sec)*1000 + (tv1.tv_usec-tv2.tv_usec)/1000)


#define Multi_CMD \
"-3\r\n$3\r\nSET\r\n$5\r\nk1 \r\n\r\n$5\r\nv1 \r\n\r\n" \
"-2\r\n$3\r\nGET\r\n$5\r\nk1 \r\n\r\n" \
"-3\r\n$3\r\nMOD\r\n$5\r\nk1 \r\n\r\n$5\r\nv2 \r\n\r\n" \
"-2\r\n$5\r\nEXIST\r\n$5\r\nk1 \r\n\r\n" \
"-2\r\n$3\r\nDEL\r\n$5\r\nk1 \r\n\r\n" \
"-2\r\n$3\r\nGET\r\n$5\r\nk1 \r\n\r\n"

/*
"SET K1 V2" \
"GET K1" \
"MOD K1 V2" \
"EXIST K1" \
"DEL K1" \
"GET K1" 
*/

static char msg[100]; 

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h> // recv/send依赖的头文件


char* dynamic_recv_msg(int connfd, int* out_len) {
    if (out_len == NULL) {
        fprintf(stderr, "out_len参数不能为空\n");
        return NULL;
    }
    *out_len = 0; // 初始化实际接收长度为0

    // 1. 初始缓冲区大小（4KB，可根据实际场景调整）
    size_t buf_size = 4096;
    char* buf = (char*)malloc(buf_size);
    if (buf == NULL) {
        perror("malloc initial buffer failed");
        return NULL;
    }
    memset(buf, 0, buf_size); // 初始化缓冲区为0

    ssize_t recv_len; // 单次recv的字节数
    while (1) {
        // 计算缓冲区剩余可用空间（预留1字节给'\0'）
        size_t remaining = buf_size - *out_len - 1;
        if (remaining == 0) {
            // 2. 缓冲区满，自动扩容（翻倍）
            size_t new_size = buf_size * 2;
            char* new_buf = (char*)realloc(buf, new_size);
            if (new_buf == NULL) {
                perror("realloc buffer failed");
                free(buf); // 扩容失败，释放原有内存
                return NULL;
            }
            buf = new_buf;
            buf_size = new_size;
            remaining = buf_size - *out_len - 1; // 重新计算剩余空间
            fprintf(stdout, "缓冲区扩容至%zu字节\n", buf_size);
        }

        // 3. 接收数据（非阻塞/阻塞模式均可，此处为默认阻塞）
        recv_len = recv(connfd, buf + *out_len, remaining, 0);
        if (recv_len < 0) {
            perror("recv data failed");
            free(buf);
            return NULL;
        } else if (recv_len == 0) {
            // 连接关闭，接收完成
            fprintf(stdout, "数据接收完成，共接收%d字节\n", *out_len);
            break;
        }

        // 4. 更新已接收长度
        *out_len += recv_len;
    }

    // 5. 确保字符串以'\0'结尾，避免打印/处理乱码
    buf[*out_len] = '\0';
    return buf;
}


void send_msg(int connfd,char *msg,int length){
    int res = send(connfd, msg, length, 0);
    if(res < 0){
        perror("send");
        exit(1);
    }
}


void recv_msg(int connfd, char *msg, int length){
    int res = recv(connfd, msg, length, 0);
    if(res < 0){
        perror("recv");
        exit(1);
    }
}

/**
 * 构造RESP协议请求（支持任意命令，如SET/GET/DEL）
 * @param cmd 命令参数数组（如{"SET", "my key", "my\nvalue"}）
 * @param cmd_len 命令参数个数（如SET是3个参数）
 * @param resp_buf 输出RESP请求的缓冲区
 * @param buf_size 缓冲区大小
 * @return 成功返回构造的请求长度，失败返回-1
 */
int build_resp_request(char *cmd[], int cmd_len, char *resp_buf, int buf_size) {
    if (!cmd || !resp_buf || cmd_len <= 0 || buf_size <= 0) {
        return -1;
    }

    int pos = 0;
    // 1. 构造RESP数组头：*N\r\n
    int ret = snprintf(resp_buf + pos, buf_size - pos, "+%d\r\n", cmd_len);
    if (ret < 0 || ret >= buf_size - pos) {
        return -1;
    }
    pos += ret;
    // 2. 构造每个参数的批量字符串：$len\r\ncontent\r\n
    for (int i = 0; i < cmd_len; i++) {
        int str_len = strlen(cmd[i]);
        ret = snprintf(resp_buf + pos, buf_size - pos, "$%d\r\n%s\r\n", str_len, cmd[i]);
        // printf("%d\n",str_len);
        if (ret < 0 || ret >= buf_size - pos) {
            return -1;
        }
        pos += ret;
    }
    
    return pos;
}

void testcase(int connfd,char *msg,char *pattern,char *casename){
    if (!msg || !pattern || !casename) return ;
    send_msg(connfd, msg, strlen(msg));
    char result[MAX_MSG_LENGTH] = {0};
    recv_msg(connfd, result, MAX_MSG_LENGTH);
    
    if (strcmp(result, pattern) == 0){
        //printf("==>PASS -> %s\n", casename);
    } else {
        printf("==> FAILED -> %s, '%s' != '%s' \r\n", casename, result, pattern);
        exit(1);
    }
}

int connect_tcpserver(const char *ip,unsigned short port){

    int connfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in server_addr;
    memset(&server_addr, 0, sizeof(struct sockaddr_in));
    
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = inet_addr(ip);
    server_addr.sin_port = htons(port);

    if(0 != connect(connfd, (struct sockaddr*)&server_addr, sizeof(struct sockaddr_in))){
        perror("connect");
        return -1;
    }
    return connfd;

}
void array_testcase_10w(int connfd){
    int count = 100000;
    
    struct timeval tv_begin;
    gettimeofday(&tv_begin, NULL);
    int i=0;
    for(i = 0;i < count;i ++ ){
        sprintf(msg,"*3\r\n$3\r\nSET\r\n$13\r\nteacher%06d\r\n$2\r\ntu\r\n", i);
        testcase(connfd,msg, "OK\r\n", "SET-Teacher");
    }
    struct timeval tv_end;
    gettimeofday(&tv_end, NULL);
    int time_used = TIME_SUB_MS(tv_end, tv_begin);//ms

    printf("array testcase --> timeused:%d, qps:%d\n",time_used,100000*1000/time_used);
}

void rbtree_testcase_10w(int connfd){
    int count = 100000;

    struct timeval tv_begin;
    gettimeofday(&tv_begin, NULL);
    int i=0;
    for(i = 0;i < count;i ++ ){
        sprintf(msg,"*3\r\n$4\r\nRSET\r\n$13\r\nteacher%06d\r\n$2\r\ntu\r\n", i);
        testcase(connfd,msg, "OK\r\n", "RSET-Teacher");
    }
    struct timeval tv_end;
    gettimeofday(&tv_end, NULL);
    int time_used = TIME_SUB_MS(tv_end, tv_begin);//ms

    printf("rbtree testcase --> timeused:%d, qps:%d\n",time_used,100000*1000/time_used);
}

void hash_testcase_10w(int connfd){
    int count = 100000;

    struct timeval tv_begin;
    gettimeofday(&tv_begin, NULL);
    int i=0;
    for(i = 0;i < count;i ++ ){

        sprintf(msg,"*3\r\n$4\r\nHSET\r\n$13\r\nteacher%06d\r\n$2\r\ntu\r\n", i);
        testcase(connfd,msg, "OK\r\n", "HSET-Teacher");

    }
    struct timeval tv_end;
    gettimeofday(&tv_end, NULL);
    int time_used = TIME_SUB_MS(tv_end, tv_begin);//ms

    printf("hash testcase --> timeused:%d, qps:%d\n",time_used,100000*1000/time_used);
}

void skiptable_testcase_10w(int connfd){
    int count = 100000;

    struct timeval tv_begin;
    gettimeofday(&tv_begin, NULL);
    int i=0;
    for(i = 0;i < count;i ++ ){

        sprintf(msg, "*3\r\n$4\r\nSSET\r\n$13\r\nteacher%06d\r\n$2\r\ntu\r\n", i);
        testcase(connfd,msg, "OK\r\n", "SSET-Teacher");

    }
    struct timeval tv_end;
    gettimeofday(&tv_end, NULL);
    int time_used = TIME_SUB_MS(tv_end, tv_begin);//ms

    printf("skiptable testcase --> timeused:%d, qps:%d\n",time_used,100000*1000/time_used);
}

void multi_testcase(int connfd){
    send_msg(connfd, Multi_CMD, strlen(Multi_CMD));
    char result[MAX_MSG_LENGTH] = {0};
    recv_msg(connfd, result, MAX_MSG_LENGTH);
    printf("%s",result);
}

void article_testcase(int connfd){
    char result_info[MAX_BUF_SIZE] = {0}; 
    char *file_key = NULL;              
    char *file_value = NULL;             
    char *data = NULL;                    

    FILE *fp = fopen("article.txt", "rb");
    if(!fp){
        perror("fopen article.txt failed");
        exit(1);
    }
    fseek(fp, 0, SEEK_END);
    long file_len = ftell(fp);
    rewind(fp);

    data = (char *)malloc(file_len + 1);
    if(!data){
        perror("malloc data failed");
        fclose(fp);
        exit(1);
    }
    size_t read_len = fread(data, 1, file_len, fp);
    data[read_len] = '\0';
    fclose(fp);

    // 步骤2：拆分key和value（按"key: "和"value: "分隔）
    char *key_prefix = strstr(data, "key: ");
    char *value_prefix = strstr(data, "value: ");
    if(!key_prefix || !value_prefix){
        sprintf(result_info, "文件格式错误：未找到key: 或value: 分隔符");
        printf("%s\n", result_info);
        free(data);
        return;
    }
    // 提取key内容：key_prefix+5（跳过"key: "）到value_prefix前
    key_prefix += 5; // "key: "长度为5，指针移到key内容起始处
    long key_len = value_prefix - key_prefix;
    file_key = (char *)malloc(key_len + 1);
    if(!file_key){
        perror("malloc file_key failed");
        free(data);
        exit(1);
    }
    strncpy(file_key, key_prefix, key_len);
    file_key[key_len] = '\0'; // 手动加字符串结束符

    // 提取value内容：value_prefix+7（跳过"value: "）到文件末尾
    value_prefix += 7; // "value: "长度为7，指针移到value内容起始处
    long value_len = file_len - (value_prefix - data);
    file_value = (char *)malloc(value_len + 1);
    if(!file_value){
        perror("malloc file_value failed");
        free(file_key);
        free(data);
        exit(1);
    }
    strncpy(file_value, value_prefix, value_len);
    file_value[value_len] = '\0';

    // 步骤3：构造SET命令（file_key为key，file_value为value）
    char *set_cmd[] = {"SET", file_key, file_value};
    int cmd_len = 3;

    // 计算构造RESP请求所需的总长度（避免缓冲区溢出）
    char header_buf[32];
    int header_len = snprintf(header_buf, sizeof(header_buf), "*%d\r\n", cmd_len);
    if(header_len < 0){
        sprintf(result_info, "构造请求头失败");
        printf("%s\n", result_info);
        goto FREE_MEM;
    }
    // 累加总长度：数组头 + 每个参数的RESP格式（$len\r\ncontent\r\n）
    long total_req_len = header_len;
    for(int i=0; i<cmd_len; i++){
        int content_len = strlen(set_cmd[i]);
        char len_prefix[32];
        int len_prefix_len = snprintf(len_prefix, sizeof(len_prefix), "$%d\r\n", content_len);
        if(len_prefix_len < 0){
            sprintf(result_info, "计算参数%d长度失败", i);
            printf("%s\n", result_info);
            goto FREE_MEM;
        }
        total_req_len += len_prefix_len + content_len + 2; // +2是结尾"\r\n"
    }
    // 动态分配请求缓冲区（+16留安全余量）
    char *req_buf = (char *)malloc(total_req_len + 16);
    if(!req_buf){
        sprintf(result_info, "分配请求缓冲区失败");
        printf("%s\n", result_info);
        goto FREE_MEM;
    }
    memset(req_buf, 0, total_req_len + 16);
    
    // 构造RESP请求
    int req_len = build_resp_request(set_cmd, cmd_len, req_buf, total_req_len + 16);
    if(req_len < 0){
        sprintf(result_info, "构造RESP请求失败");
        printf("%s\n", result_info);
        free(req_buf);
        goto FREE_MEM;
    }
    printf("%d\n", req_len);
    // 步骤4：发送请求并接收响应
    send_msg(connfd, req_buf, req_len);
    //free(req_buf); // 发送后释放请求缓冲区
    // 动态接收响应（避免固定缓冲区溢出）
    // int resp_len;
    // char *resp = dynamic_recv_msg(connfd, &resp_len);
    // if(!resp){
    //     sprintf(result_info, "接收响应失败");
    //     printf("%s\n", result_info);
    //     goto FREE_MEM;
    // }
    // printf("%s\n", resp);
    // free(resp);
    char result[MAX_MSG_LENGTH] = {0};
    recv_msg(connfd, result, MAX_MSG_LENGTH);
    printf("%s",result);
FREE_MEM:
    free(data);
    free(file_key);
    free(file_value);
}
//testcase 192.168.134.130 2000
int main(int argc,char *argv[]){
    if(argc !=4){
        printf("arg error\n");
        return -1;
    }
    char *ip = argv[1];
    int port = atoi(argv[2]);
    int connfd = connect_tcpserver(ip, port);
    int case_mode = atoi(argv[3]);
    if(case_mode == 0) {
        array_testcase_10w(connfd); //测10wqps
        rbtree_testcase_10w(connfd);
        hash_testcase_10w(connfd);
        skiptable_testcase_10w(connfd);   
    }
    else if(case_mode == 1) multi_testcase(connfd);//测多条指令同时执行
    else article_testcase(connfd);//测长文章
    return 0;
} 
/*
*3\r\n$3\r\nSET\r\n$5\r\nk1 \r\n\r\n$5\r\nv1 \r\n\r\n
*3\r\n$4\r\nRSET\r\n$5\r\nk1 \r\n\r\n$5\r\nv1 \r\n\r\n
*3\r\n$4\r\nHSET\r\n$5\r\nk1 \r\n\r\n$5\r\nv1 \r\n\r\n
*3\r\n$4\r\nSSET\r\n$5\r\nk1 \r\n\r\n$5\r\nv1 \r\n\r\n

-3\r\n$3\r\nSET\r\n$5\r\nk1 \r\n\r\n$5\r\nv1 \r\n\r\n
-3\r\n$4\r\nRSET\r\n$5\r\nk1 \r\n\r\n$5\r\nv1 \r\n\r\n
-3\r\n$4\r\nHSET\r\n$5\r\nk1 \r\n\r\n$5\r\nv1 \r\n\r\n
-3\r\n$4\r\nSSET\r\n$5\r\nk1 \r\n\r\n$5\r\nv1 \r\n\r\n

*2\r\n$3\r\nGET\r\n$13\r\nteacher099999\r\n
*2\r\n$4\r\nRGET\r\n$13\r\nteacher099999\r\n
*2\r\n$4\r\nHGET\r\n$13\r\nteacher099999\r\n
*2\r\n$4\r\nSGET\r\n$13\r\nteacher099999\r\n

-2\r\n$3\r\nGET\r\n$13\r\nteacher099999\r\n
-2\r\n$4\r\nRGET\r\n$13\r\nteacher099999\r\n
-2\r\n$4\r\nHGET\r\n$13\r\nteacher099999\r\n
-2\r\n$4\r\nSGET\r\n$13\r\nteacher099999\r\n

+2\r\n$3\r\nGET\r\n$18\r\narticle_3b8d1f6a\r\n\r\n
*/
/*
*单条  正常返回
+文章  不存储
-批量  返回追加
*/