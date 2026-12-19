CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Wshadow -D_GNU_SOURCE -pthread
LDFLAGS += -pthread

all: muse-server

muse-server: muse-server.c json.c json.h
	$(CC) $(CFLAGS) -o $@ muse-server.c json.c $(LDFLAGS)

clean:
	rm -f muse-server

.PHONY: all clean
