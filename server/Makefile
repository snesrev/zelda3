CC ?= cc
CFLAGS ?= -O2 -Wall

zelda3_server: server.c ../src/net_protocol.h
	$(CC) $(CFLAGS) -o $@ server.c

clean:
	rm -f zelda3_server
