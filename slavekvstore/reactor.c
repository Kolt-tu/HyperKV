#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include <poll.h>
#include <sys/epoll.h>
#include <errno.h>
#include <sys/time.h>


#include "server.h"


#define CONNECTION_SIZE			1024 // 1024 * 1024

#define MAX_PORTS			1

#define TIME_SUB_MS(tv1, tv2)  ((tv1.tv_sec - tv2.tv_sec) * 1000 + (tv1.tv_usec - tv2.tv_usec) / 1000)



int kvs_request(struct conn *c){
        //printf("recv %d :%s\n",c->rlength,c->rbuffer);
        c->wlength=kvs_handler(c->rbuffer,c->rlength,c->wbuffer);
}


int kvs_response(struct conn *c){
    
}

int accept_cb(int fd);
int recv_cb(int fd);
int send_cb(int fd);



int epfd = 0;
struct timeval begin;



struct conn conn_list[CONNECTION_SIZE] = {0};
// fd


int set_event(int fd, int event, int flag) {

	if (flag) {  // non-zero add

		struct epoll_event ev;
		ev.events = event;
		ev.data.fd = fd;
		epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);

	} else {  // zero mod

		struct epoll_event ev;
		ev.events = event;
		ev.data.fd = fd;
		epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &ev);
		
	}
	

}

void conn_buffer_init(struct conn *c) {
    c->rsize = BUFFER_INITIAL_SIZE;
    c->rbuffer = (char*)malloc(c->rsize);
    c->rlength = 0;

    c->wsize = BUFFER_INITIAL_SIZE;
    c->wbuffer = (char*)malloc(c->wsize);
    c->wlength = 0;
}

void conn_buffer_free(struct conn *c) {
    if (c->rbuffer) {
        free(c->rbuffer);
        c->rbuffer = NULL;
    }
    if (c->wbuffer) {
        free(c->wbuffer);
        c->wbuffer = NULL;
    }
    c->rsize = 0;
    c->rlength = 0;
    c->wsize = 0;
    c->wlength = 0;
}


void conn_buffer_resize_read(struct conn *c, int needed) {
    if (c->rsize - c->rlength < needed) {
        int new_size = c->rsize * 2;
        // Ensure new size is enough
        while (new_size - c->rlength < needed) {
            new_size *= 2;
        }
        c->rbuffer = (char*)realloc(c->rbuffer, new_size);
        c->rsize = new_size;
        // printf("fd: %d resize rbuffer to %d\n", c->fd, c->rsize);
    }
}


void conn_buffer_resize_write(struct conn *c, int needed) {
    if (c->wsize < needed) {
        int new_size = c->wsize * 2;
        while (new_size < needed) {
            new_size *= 2;
        }
        c->wbuffer = (char*)realloc(c->wbuffer, new_size);
        c->wsize = new_size;
    }
}
int event_register(int fd, int event) {
    if (fd < 0) return -1;

    conn_list[fd].fd = fd;
    conn_list[fd].r_action.recv_callback = recv_cb;
    conn_list[fd].send_callback = send_cb;

    if (conn_list[fd].rbuffer == NULL) {
        conn_buffer_init(&conn_list[fd]);
    } else {
      
        conn_list[fd].rlength = 0;
        conn_list[fd].wlength = 0;
        memset(conn_list[fd].rbuffer, 0, conn_list[fd].rsize);
        memset(conn_list[fd].wbuffer, 0, conn_list[fd].wsize);
    }

    set_event(fd, event, 1);
}


// listenfd(sockfd) --> EPOLLIN --> accept_cb
int accept_cb(int fd) {

	struct sockaddr_in  clientaddr;
	socklen_t len = sizeof(clientaddr);

	int clientfd = accept(fd, (struct sockaddr*)&clientaddr, &len);
	//printf("accept finshed: %d\n", clientfd);
	if (clientfd < 0) {
		printf("accept errno: %d --> %s\n", errno, strerror(errno));
		return -1;
	}
	
	event_register(clientfd, EPOLLIN);  // | EPOLLET

	if ((clientfd % 1000) == 0) {

		struct timeval current;
		gettimeofday(&current, NULL);

		int time_used = TIME_SUB_MS(current, begin);
		memcpy(&begin, &current, sizeof(struct timeval));
		

		printf("accept finshed: %d, time_used: %d\n", clientfd, time_used);

	}

	return 0;
}


int recv_cb(int fd) {
    struct conn *c = &conn_list[fd];

    // 1. Expand buffer if running low on space (e.g., less than 4KB left)
    conn_buffer_resize_read(c, 4096);

    // 2. Recv into the buffer at the current offset (rlength)
    //    We do NOT memset 0 the whole buffer here anymore.
    int count = recv(fd, c->rbuffer + c->rlength, c->rsize - c->rlength - 1, 0);

    if (count == 0) { // disconnect
        printf("client disconnect: %d\n", fd);
        close(fd);
        epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
        conn_buffer_free(c); // Free memory
        return 0;
    } else if (count < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0; // Non-blocking wait
        printf("count: %d, errno: %d, %s\n", count, errno, strerror(errno));
        close(fd);
        epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
        conn_buffer_free(c); // Free memory
        return 0;
    }

    // 3. Update length
    c->rlength += count;
    c->rbuffer[c->rlength] = '\0'; // Safety null-terminator

    // 4. Prepare Write Buffer (Heuristic: make it at least as big as read buffer)
    conn_buffer_resize_write(c, c->rlength * 2 > BUFFER_INITIAL_SIZE ? c->rlength * 2 : BUFFER_INITIAL_SIZE);

    // 5. Call Handler
    // Note: kvs_handler (kvs_protocol) will parse the buffer.
    // If you implemented a robust parser, checking "complete packet" would happen here.
    // For now, we assume the dynamic buffer caught the whole message or we try to parse what we have.
#if ENABLE_KVSTORE
    // Only try to handle if we have data. 
    // Ideally, kvs_handler should return "0" if packet is incomplete. 
    // Currently, we just execute.
    c->wlength = kvs_handler(c->rbuffer, c->rlength, c->wbuffer);
#endif

    // 6. If we generated a response, get ready to send
    if (c->wlength > 0) {
        set_event(fd, EPOLLOUT, 0);
    }

    return count;
}


int send_cb(int fd) {
    struct conn *c = &conn_list[fd];

    // ... (Your existing WebSocket/HTTP logic if needed, omitted for brevity) ...

    int count = 0;
    if (c->wlength > 0) {
        count = send(fd, c->wbuffer, c->wlength, 0);
    }

    if (count < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        close(fd);
        conn_buffer_free(c);
        return 0;
    }

    // SUCCESSFUL SEND: Now we are ready for the next request.
    // Reset Read Buffer for the next command
    c->rlength = 0;
    c->wlength = 0;
    
    // Optional: We don't free here, we keep the expanded buffer 
    // for performance on the next large request.
    
    set_event(fd, EPOLLIN, 0); // Wait for next request

    return count;
}


int R_init_server(unsigned short port) {

	int sockfd = socket(AF_INET, SOCK_STREAM, 0);

	struct sockaddr_in servaddr;
	servaddr.sin_family = AF_INET;
	servaddr.sin_addr.s_addr = htonl(INADDR_ANY); // 0.0.0.0
	servaddr.sin_port = htons(port); // 0-1023, 

	if (-1 == bind(sockfd, (struct sockaddr*)&servaddr, sizeof(struct sockaddr))) {
		printf("bind failed: %s\n", strerror(errno));
	}

	listen(sockfd, 10);
	printf("listen finshed: %d\n", sockfd); // 3 

	return sockfd;

}

int reactor_main(unsigned short port,msg_handler handler) {
    kvs_handler=handler;

	epfd = epoll_create(1);

	int i = 0;

	for (i = 0;i < MAX_PORTS;i ++) {
		
		int sockfd = R_init_server(port + i);
		
		conn_list[sockfd].fd = sockfd;
		conn_list[sockfd].r_action.recv_callback = accept_cb;
		
		set_event(sockfd, EPOLLIN, 1);
	}

	gettimeofday(&begin, NULL);

	while (1) { // mainloop

		struct epoll_event events[1024] = {0};
		int nready = epoll_wait(epfd, events, 1024, -1);

		int i = 0;
		for (i = 0;i < nready;i ++) {

			int connfd = events[i].data.fd;

#if 0
			if (events[i].events & EPOLLIN) {
				conn_list[connfd].r_action.recv_callback(connfd);
			} else if (events[i].events & EPOLLOUT) {
				conn_list[connfd].send_callback(connfd);
			}

#else 
			if (events[i].events & EPOLLIN) {
				conn_list[connfd].r_action.recv_callback(connfd);
			} 

			if (events[i].events & EPOLLOUT) {
				conn_list[connfd].send_callback(connfd);
			}
#endif
		}

	}
	

}
