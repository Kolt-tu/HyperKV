CC = gcc
AR = ar
CFLAGS = -O2 -Wall -fPIC -I./core -I..

SRCS = core/nty_coroutine.c
OBJS = core/nty_coroutine.o
TARGET = libntyco.a

all: $(TARGET)

$(TARGET): $(OBJS)
	$(AR) rcs $@ $^

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET)
