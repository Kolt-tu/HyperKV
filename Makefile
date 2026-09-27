CC = gcc
TARGET = kvstore
SRCS = kvstore.c masterserver.c hook_tcpserver.c uring_tcp_server.c reactor.c kvs_array.c kvs_rbtree.c kvs_hash.c kvs_skiptable.c  mempool.c config.c log.c journal.c
INC = -I ./submodule/core -I/usr/include
LIBS = -L ./submodule -lntyco -luring -L/usr/lib/x86_64-linux-gnu -ljemalloc -ldl -lpthread

all:
	$(CC) -o $(TARGET) $(SRCS) $(INC) $(LIBS)

clean:
	rm -rf $(TARGET)
