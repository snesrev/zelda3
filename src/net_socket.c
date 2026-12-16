#include "net_socket.h"
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#endif
typedef SOCKET RawSock;
#define RAW_INVALID INVALID_SOCKET
static int LastError(void) { return WSAGetLastError(); }
#define ERR_WOULDBLOCK WSAEWOULDBLOCK
#define ERR_INPROGRESS WSAEWOULDBLOCK
#define close_raw closesocket
static void EnsureInit(void) {
  static int done;
  if (!done) {
    WSADATA wsa;
    WSAStartup(0x0202, &wsa);
    done = 1;
  }
}
static void SetNonBlocking(RawSock s) { u_long on = 1; ioctlsocket(s, FIONBIO, &on); }
#define SEND_FLAGS 0
#else
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int RawSock;
#define RAW_INVALID (-1)
static int LastError(void) { return errno; }
#define ERR_WOULDBLOCK EWOULDBLOCK
#define ERR_INPROGRESS EINPROGRESS
#define close_raw close
static void EnsureInit(void) {}
static void SetNonBlocking(RawSock s) { fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK); }
#ifdef MSG_NOSIGNAL
#define SEND_FLAGS MSG_NOSIGNAL
#else
#define SEND_FLAGS 0
#endif
#endif

static int IsWouldBlock(int err) {
#ifndef _WIN32
  if (err == EAGAIN) return 1;
#endif
  return err == ERR_WOULDBLOCK;
}

NetSock NetSock_StartConnect(const char *host, int port) {
  EnsureInit();
  struct addrinfo hints, *res = NULL;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  char port_str[16];
  snprintf(port_str, sizeof(port_str), "%d", port);
  if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res)
    return NETSOCK_INVALID;
  RawSock s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (s == RAW_INVALID) {
    freeaddrinfo(res);
    return NETSOCK_INVALID;
  }
  SetNonBlocking(s);
  int one = 1;
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
  int r = connect(s, res->ai_addr, (int)res->ai_addrlen);
  freeaddrinfo(res);
  if (r != 0 && LastError() != ERR_INPROGRESS && !IsWouldBlock(LastError())) {
    close_raw(s);
    return NETSOCK_INVALID;
  }
  return (NetSock)s;
}

int NetSock_PollConnect(NetSock ns) {
  RawSock s = (RawSock)ns;
  fd_set wr, ex;
  FD_ZERO(&wr);
  FD_ZERO(&ex);
  FD_SET(s, &wr);
  FD_SET(s, &ex);
  struct timeval tv = { 0, 0 };
  if (select((int)s + 1, NULL, &wr, &ex, &tv) < 0)
    return -1;
  if (FD_ISSET(s, &ex))
    return -1;
  if (!FD_ISSET(s, &wr))
    return 0;
  int err = 0;
  socklen_t len = sizeof(err);
  if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &len) != 0 || err != 0)
    return -1;
  return 1;
}

int NetSock_Send(NetSock s, const void *data, size_t n) {
  int r = send((RawSock)s, (const char *)data, (int)n, SEND_FLAGS);
  if (r < 0)
    return IsWouldBlock(LastError()) ? 0 : -1;
  return r;
}

int NetSock_Recv(NetSock s, void *data, size_t n) {
  int r = recv((RawSock)s, (char *)data, (int)n, 0);
  if (r == 0)
    return -1;
  if (r < 0)
    return IsWouldBlock(LastError()) ? 0 : -1;
  return r;
}

void NetSock_Close(NetSock s) {
  if (s != NETSOCK_INVALID)
    close_raw((RawSock)s);
}
