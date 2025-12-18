#include <stdio.h>
#include <stdlib.h>
#include <arpa/inet.h>
#include <string.h>   // 包含 strlen、strcmp、memset
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/time.h>
#include <unistd.h>
#define MAX_MSG_LENGTH 1024
#define TIME_SUB_MS(tv1, tv2) ((tv1.tv_sec-tv2.tv_sec)*1000 + (tv1.tv_usec-tv2.tv_usec)/1000)

#define ARTICLE_CONTENT \
"SET Acticle Continuous Learning: The Core of Thriving in Tech." \
"In the fast-paced world of technology, change is the only constant. New programming languages emerge, frameworks evolve, and industry best practices shift overnight. For developers, continuous learning isn’t just an option—it’s a necessity to stay relevant." \
"Curiosity drives learning: mastering C pointers, navigating Git workflows, or exploring high-performance networking, every skill builds on the last. Debugging a syntax error or a 'multiple definition' bug isn’t a setback, but a chance to deepen understanding." \
"Practical application turns theory into mastery: writing code, building projects, and collaborating with peers transform passive knowledge into active expertise. The tech community thrives on shared learning—forums like Stack Overflow offer invaluable insights." \
"Ultimately, learning is a lifelong commitment. In tech, those who stop learning risk being left behind. "

#define Multi_CMD \
"MULTI\n" \
"SET K1 V1\n" \
"GET K1\n" \
"MOD K1 V2\n" \
"EXIST K1\n" \
"DEL K1\n" \
"GET K1\n" \
"END"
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
    int count = 10000;

    struct timeval tv_begin;
    gettimeofday(&tv_begin, NULL);
    int i=0;
    for(i = 0;i < count;i ++ ){

        testcase(connfd,"SET Teacher tu", "OK\r\n", "SET-Teacher");
        testcase(connfd,"GET Teacher", "tu\r\n", "GET-Teacher");
        testcase(connfd,"MOD Teacher TU", "OK\r\n", "MOD-Teacher");
        testcase(connfd,"GET Teacher", "TU\r\n", "GET-Teacher");
        testcase(connfd,"EXIST Teacher", "EXIST\r\n", "EXIST-Teacher");
        testcase(connfd,"SET Teacher king", "key EXIST\r\n", "SET-Teacher");
        testcase(connfd,"DEL Teacher", "OK\r\n", "DEL-Teacher");
        testcase(connfd,"GET Teacher", "NO EXIST\r\n", "GET-Teacher");
        testcase(connfd,"MOD Teacher tu", "NO EXIST\r\n", "MOD-Teacher");
        testcase(connfd,"EXIST Teacher", "NO EXIST\r\n", "EXIST-Teacher");
        
    }
    struct timeval tv_end;
    gettimeofday(&tv_end, NULL);
    int time_used = TIME_SUB_MS(tv_end, tv_begin);//ms

    printf("array testcase --> timeused:%d, qps:%d\n",time_used,100000*1000/time_used);
}

void rbtree_testcase_10w(int connfd){
    int count = 10000;

    struct timeval tv_begin;
    gettimeofday(&tv_begin, NULL);
    int i=0;
    for(i = 0;i < count;i ++ ){
        testcase(connfd,"RSET Teacher tu", "OK\r\n", "RSET-Teacher");
        testcase(connfd,"RGET Teacher", "tu\r\n", "RGET-Teacher");
        testcase(connfd,"RMOD Teacher TU", "OK\r\n", "RMOD-Teacher");
        testcase(connfd,"RGET Teacher", "TU\r\n", "RGET-Teacher");
        testcase(connfd,"REXIST Teacher", "EXIST\r\n", "REXIST-Teacher");
        testcase(connfd,"RSET Teacher king", "key EXIST\r\n", "RSET-Teacher");
        testcase(connfd,"RDEL Teacher", "OK\r\n", "RDEL-Teacher");
        testcase(connfd,"RGET Teacher", "NO EXIST\r\n", "RGET-Teacher");
        testcase(connfd,"RMOD Teacher tu", "NO EXIST\r\n", "RMOD-Teacher");
        testcase(connfd,"REXIST Teacher", "NO EXIST\r\n", "REXIST-Teacher");
    }
    struct timeval tv_end;
    gettimeofday(&tv_end, NULL);
    int time_used = TIME_SUB_MS(tv_end, tv_begin);//ms

    printf("rbtree testcase --> timeused:%d, qps:%d\n",time_used,100000*1000/time_used);
}

void hash_testcase_10w(int connfd){
    int count = 10000;

    struct timeval tv_begin;
    gettimeofday(&tv_begin, NULL);
    int i=0;
    for(i = 0;i < count;i ++ ){

        testcase(connfd,"HSET Teacher tu", "OK\r\n", "HSET-Teacher");
        testcase(connfd,"HGET Teacher", "tu\r\n", "HGET-Teacher");
        testcase(connfd,"HMOD Teacher TU", "OK\r\n", "HMOD-Teacher");
        testcase(connfd,"HGET Teacher", "TU\r\n", "HGET-Teacher");
        testcase(connfd,"HEXIST Teacher", "EXIST\r\n", "HEXIST-Teacher");
        testcase(connfd,"HSET Teacher king", "key EXIST\r\n", "HSET-Teacher");
        testcase(connfd,"HDEL Teacher", "OK\r\n", "HDEL-Teacher");
        testcase(connfd,"HGET Teacher", "NO EXIST\r\n", "HGET-Teacher");
        testcase(connfd,"HMOD Teacher tu", "NO EXIST\r\n", "HMOD-Teacher");
        testcase(connfd,"HEXIST Teacher", "NO EXIST\r\n", "HEXIST-Teacher");

    }
    struct timeval tv_end;
    gettimeofday(&tv_end, NULL);
    int time_used = TIME_SUB_MS(tv_end, tv_begin);//ms

    printf("hash testcase --> timeused:%d, qps:%d\n",time_used,100000*1000/time_used);
}

void skiptable_testcase_10w(int connfd){
    int count = 10000;

    struct timeval tv_begin;
    gettimeofday(&tv_begin, NULL);
    int i=0;
    for(i = 0;i < count;i ++ ){

        testcase(connfd,"SSET Teacher tu", "OK\r\n", "SSET-Teacher");
        testcase(connfd,"SGET Teacher", "tu\r\n", "SGET-Teacher");
        testcase(connfd,"SMOD Teacher TU", "OK\r\n", "SMOD-Teacher");
        testcase(connfd,"SGET Teacher", "TU\r\n", "SGET-Teacher");
        testcase(connfd,"SEXIST Teacher", "EXIST\r\n", "SEXIST-Teacher");
        testcase(connfd,"SHSET Teacher king", "key EXIST\r\n", "SHSET-Teacher");
        testcase(connfd,"SDEL Teacher", "OK\r\n", "SDEL-Teacher");
        testcase(connfd,"SGET Teacher", "NO EXIST\r\n", "SGET-Teacher");
        testcase(connfd,"SMOD Teacher tu", "NO EXIST\r\n", "SMOD-Teacher");
        testcase(connfd,"SEXIST Teacher", "NO EXIST\r\n", "SEXIST-Teacher");

    }
    struct timeval tv_end;
    gettimeofday(&tv_end, NULL);
    int time_used = TIME_SUB_MS(tv_end, tv_begin);//ms

    printf("hash testcase --> timeused:%d, qps:%d\n",time_used,100000*1000/time_used);
}

void easy_testcase(int connfd){
    testcase(connfd,"SET Teacher tu", "OK\r\n", "SET-Teacher");
    testcase(connfd,"SET Doctor long", "OK\r\n", "SET-Doctor");
    testcase(connfd,"SET Student qing", "OK\r\n", "SET-Student");
    testcase(connfd,"SET Chef cola", "OK\r\n", "SET-Chef");
    testcase(connfd,"SET Electrician klot", "OK\r\n", "SET-Electrician");
    testcase(connfd,"GET Teacher", "tu\r\n", "GET-Teacher");
    testcase(connfd,"GET Doctor", "long\r\n", "GET-Doctor");
    testcase(connfd,"EXIST Teacher", "EXIST\r\n", "EXIST-Teacher");
    testcase(connfd,"MOD Teacher TU", "OK\r\n", "MOD-Teacher");
    testcase(connfd,"DEL Teacher", "OK\r\n", "DEL-Teacher");
}

void multi_testcase(int connfd){
    testcase(connfd,Multi_CMD, "Multi OK\r\n", "SEND-Multi");
}

void article_testcase(int connfd){
    testcase(connfd,ARTICLE_CONTENT, "OK\r\n", "SET-Article");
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
   
    if(case_mode == 0) easy_testcase(connfd);//测持久化
    else if(case_mode == 1) multi_testcase(connfd);//测多条指令同时执行
    else if(case_mode == 2) article_testcase(connfd);//测长文章
    else {
        array_testcase_10w(connfd); //测10wqps
        //rbtree_testcase_10w(connfd);
        //hash_testcase_10w(connfd);
        //skiptable_testcase_10w(connfd);   
    }
    testcase(connfd,"SAVE", "SAVE OK\r\n", "SAVE");
    return 0;
} 