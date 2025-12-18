CC = gcc
TARGET = kvstore
SRCS = kvstore.c masterserver.c hook_tcpserver.c uring_tcp_server.c reactor.c kvs_array.c kvs_rbtree.c kvs_hash.c kvs_skiptable.c  mempool.c
INC = -I ./NtyCo/core -I/usr/include
LIBS = -L ./NtyCo -lntyco -luring -L/usr/lib/x86_64-linux-gnu -ljemalloc

all:
	$(CC) -o $(TARGET) $(SRCS) $(INC) $(LIBS)

clean:
	rm -rf $(TARGET)
