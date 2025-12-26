#include <stdio.h>
#include <stdlib.h>
#include <arpa/inet.h>
#include <string.h>   // 包含 strlen、strcmp、memset
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/time.h>
#define MAX_MSG_LENGTH 1024
#define TIME_SUB_MS(tv1, tv2) ((tv1.tv_sec-tv2.tv_sec)*1000 + (tv1.tv_usec-tv2.tv_usec)/1000)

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

int main(){
    char *ip ="192.168.134.130";
    int port = atoi("2000");
    int connfd = connect_tcpserver(ip, port);
    struct timeval tv_begin;
    gettimeofday(&tv_begin, NULL);
    for(int i=0; i<100000; i++){
	send_msg(connfd, "hello", 6);
    char result[MAX_MSG_LENGTH] = {0};
    recv_msg(connfd, result, MAX_MSG_LENGTH);	
	}
	 struct timeval tv_end;
    gettimeofday(&tv_end, NULL);
    int time_used = TIME_SUB_MS(tv_end, tv_begin);//ms
    printf("echo testcase --> timeused:%d ms, qps:%d\n",time_used,100000*1000/time_used);
    return 0;
}