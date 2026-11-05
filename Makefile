CC = gcc
CFLAGS = -O2 -Wall -g
TARGET = kvstore
TESTCASE = Testcase
EBPF_TARGET = ebpf_sync

SRCS = kvstore.c replication.c hook_tcpserver.c uring_tcp_server.c reactor.c kvs_array.c kvs_rbtree.c kvs_hash.c kvs_skiptable.c mempool.c config.c log.c journal.c
INC = -I ./submodule/core -I/usr/include

# 自动检测系统是否已安装 liburing 与 libjemalloc（若未安装则自动使用内置兼容层）
HAS_URING := $(shell echo 'int main(){}' | $(CC) -x c - -luring -o /dev/null 2>/dev/null && echo 1 || echo 0)
HAS_JEMALLOC := $(shell echo 'int main(){}' | $(CC) -x c - -ljemalloc -o /dev/null 2>/dev/null && echo 1 || echo 0)

LIBS = -L ./submodule -lntyco
ifeq ($(HAS_URING), 1)
    LIBS += -luring
endif
ifeq ($(HAS_JEMALLOC), 1)
    LIBS += -L/usr/lib/x86_64-linux-gnu -ljemalloc
endif
LIBS += -ldl -lpthread

all: submodule/libntyco.a $(TARGET) $(TESTCASE) $(EBPF_TARGET)

submodule/libntyco.a:
	$(MAKE) -C submodule

$(TARGET): $(SRCS) submodule/libntyco.a
	$(CC) $(CFLAGS) -o $(TARGET) $(SRCS) $(INC) $(LIBS)

$(TESTCASE): tests/Testcase.c
	$(CC) $(CFLAGS) -o $(TESTCASE) tests/Testcase.c -lpthread

$(EBPF_TARGET): ebpf_sync.c
	$(CC) $(CFLAGS) -o $(EBPF_TARGET) ebpf_sync.c -lpthread

ebpf: $(EBPF_TARGET)

clean:
	$(MAKE) -C submodule clean
	rm -rf $(TARGET) $(TESTCASE) $(EBPF_TARGET)
