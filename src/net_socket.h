// Minimal non-blocking TCP client sockets for the multiplayer client.
// Kept apart from the game code so the OS socket headers never meet the game's macros.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef intptr_t NetSock;
#define NETSOCK_INVALID ((NetSock)-1)

// Starts connecting to host:port without blocking. Returns NETSOCK_INVALID on immediate failure.
NetSock NetSock_StartConnect(const char *host, int port);
// 1 = connected, 0 = still connecting, -1 = failed.
int NetSock_PollConnect(NetSock s);
// Bytes sent, 0 if it would block, -1 on error.
int NetSock_Send(NetSock s, const void *data, size_t n);
// Bytes received, 0 if nothing is available, -1 if the connection is closed or broken.
int NetSock_Recv(NetSock s, void *data, size_t n);
void NetSock_Close(NetSock s);
