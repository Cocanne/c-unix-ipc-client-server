CC ?= cc
CFLAGS ?= -std=c11 -Wall -Wextra -pedantic -pthread
CPPFLAGS ?= -D_POSIX_C_SOURCE=200809L
LDFLAGS ?= -pthread

COMMON_OBJS = common.o
SERVER_OBJS = animate_server.o $(COMMON_OBJS)
CLIENT_OBJS = animate_client.o $(COMMON_OBJS)
ANIMATE_LIB = $(wildcard libanimate.a)

ifeq ($(ANIMATE_LIB),)
SERVER_ANIMATE = animate_compat.o
else
SERVER_ANIMATE = libanimate.a
endif

.PHONY: all clean

all: animate_server animate_client

animate_server: $(SERVER_OBJS) $(SERVER_ANIMATE)
	$(CC) $(CFLAGS) -o $@ $(SERVER_OBJS) $(SERVER_ANIMATE) $(LDFLAGS)

animate_client: $(CLIENT_OBJS)
	$(CC) $(CFLAGS) -o $@ $(CLIENT_OBJS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

clean:
	rm -f animate_server animate_client *.o FIFO_C2S_* FIFO_S2C_* *.dat *.mp4 *.log
