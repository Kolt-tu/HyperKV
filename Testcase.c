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

#define ARTICLE_TITLE   "Continuous\r\n Learning: The Core of Thriving in Tech. \r\n"
#define ARTICLE_CONTENT "In\r\n the fast-paced world of technology. \r\n"

// #define ARTICLE_CONTENT \
// "In\r\n the fast-paced world of te\hnology,change is the only constant. New programming languages emerge, frameworks evolve, and industry best practices shift overnight. For developers, continuous learning isn’t just an option—it’s a necessity to stay relevant." \
// "Curiosity drives learning: mastering C pointers, navigating Git workflows, or exploring high-performance networking, every skill builds on the last. Debugging a syntax error or a 'multiple definition' bug isn’t a setback, but a chance to deepen understanding." \
// "Practical application turns theory into mastery: writing code, building projects, and collaborating with peers transform passive knowledge into active expertise. The tech community thrives on shared learning—forums like Stack Overflow offer invaluable insights." \
// "Ultimately, learning is a lifelong commitment. In tech, those who stop learning risk being left behind. "
#define Multi_CMD \
"*3\r\n$3\r\nSET\r\n$5\r\nk1 \r\n\r\n$5\r\nv1 \r\n\r\n" \
"*2\r\n$3\r\nGET\r\n$5\r\nk1 \r\n\r\n" \
"*3\r\n$3\r\nMOD\r\n$5\r\nk1 \r\n\r\n$5\r\nv2 \r\n\r\n" \
"*2\r\n$5\r\nEXIST\r\n$5\r\nk1 \r\n\r\n" \
"*2\r\n$3\r\nDEL\r\n$5\r\nk1 \r\n\r\n" \
"*2\r\n$3\r\nGET\r\n$5\r\nk1 \r\n\r\n"

/*
"SET K1 V2" \
"GET K1" \
"MOD K1 V2" \
"EXIST K1" \
"DEL K1" \
"GET K1" 
*/

static char msg[100]; 


void Sprintf(const char *str) {
    if (str == NULL) {
        printf("(NULL)\n");
        return;
    }

    int len = strlen(str);
    for (int i = 0; i < len-2; i++) {
        switch (str[i]) {
            case '\r': // 回车符
                printf("\\r");
                break;
            case '\n': // 换行符
                printf("\\n");
                break;
            case '\t': // 制表符
                printf("\\t");
                break;
            case '\\': // 反斜杠本身
                printf("\\\\");
                break;
            default: // 普通字符直接打印
                putchar(str[i]);
                break;
        }
    }
    // 最后换行
    printf("\n");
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
    int ret = snprintf(resp_buf + pos, buf_size - pos, "*%d\r\n", cmd_len);
    if (ret < 0 || ret >= buf_size - pos) {
        return -1;
    }
    pos += ret;

    // 2. 构造每个参数的批量字符串：$len\r\ncontent\r\n
    for (int i = 0; i < cmd_len; i++) {
        int str_len = strlen(cmd[i]);
        ret = snprintf(resp_buf + pos, buf_size - pos, "$%d\r\n%s\r\n", str_len, cmd[i]);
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
    char result[MAX_BUF_SIZE] = {0};
    char *set_cmd[] = {"SET",ARTICLE_TITLE,ARTICLE_CONTENT};
    char req_buf[MAX_BUF_SIZE] = {0};
    int req_len = build_resp_request(set_cmd, 3, req_buf, sizeof(req_buf));
    if (req_len < 0) {
        sprintf(result,"构造请求失败");
        return ;
    }
    send_msg(connfd, req_buf, strlen(req_buf));
    recv_msg(connfd, result, MAX_MSG_LENGTH);
    Sprintf(result);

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
    testcase(connfd,"*1\r\n$4\r\nLOAD\r\n", "LOAD OK\r\n", "LOAD");
    if(case_mode == 0) multi_testcase(connfd);//测多条指令同时执行
    else if(case_mode == 1) article_testcase(connfd);//测长文章
    else {
        array_testcase_10w(connfd); //测10wqps
        rbtree_testcase_10w(connfd);
        hash_testcase_10w(connfd);
        skiptable_testcase_10w(connfd);   
    }
    testcase(connfd,"*1\r\n$4\r\nSAVE\r\n", "SAVE OK\r\n", "SAVE");
    return 0;
} 