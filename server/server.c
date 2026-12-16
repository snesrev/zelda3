// zelda3 multiplayer server.
//
// One process, one thread, one select() loop. It keeps who is online, relays each
// player's state to the others, and decides whether a sword hit counts (PvP).
// Ideas borrowed from The Forgotten Server: opcode-based protocol, unique names per
// session, and combat validated on the server instead of trusted from the attacker.
//
// Usage: zelda3_server [port]      (default port 7171)

#include "../src/net_protocol.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdarg.h>
#include <ctype.h>
#include <time.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
typedef SOCKET sock_t;
#define SOCK_INVALID INVALID_SOCKET
#define sock_close closesocket
static bool SockWouldBlock(void) { return WSAGetLastError() == WSAEWOULDBLOCK; }
static void SockSetNonBlocking(sock_t s) { u_long on = 1; ioctlsocket(s, FIONBIO, &on); }
static uint64_t NowMs(void) { return GetTickCount64(); }
#else
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int sock_t;
#define SOCK_INVALID (-1)
#define sock_close close
static bool SockWouldBlock(void) { return errno == EAGAIN || errno == EWOULDBLOCK; }
static void SockSetNonBlocking(sock_t s) { fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK); }
static uint64_t NowMs(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
#endif

#define MAX_CLIENTS 32
#define RECV_BUF_SIZE (NET_MAX_PACKET * 4)
#define SEND_BUF_SIZE (64 * 1024)

// Combat rules
#define HIT_MAX_DISTANCE 48       // pixels between attacker and target positions
#define HIT_COOLDOWN_MS 300       // per attacker
static const uint8_t kSwordDamage[5] = { 0, 4, 8, 12, 16 };  // by sword level, in 1/8 hearts

typedef struct Client {
  sock_t sock;
  uint16_t id;
  bool logged_in;
  bool has_state;
  char name[NET_NAME_MAX + 1];
  NetPlayerState state;
  uint64_t last_hit_ms;
  uint8_t recv_buf[RECV_BUF_SIZE];
  size_t recv_len;
  uint8_t send_buf[SEND_BUF_SIZE];
  size_t send_len;
  bool dead;  // disconnect at the end of this loop iteration
} Client;

static Client g_clients[MAX_CLIENTS];
static uint16_t g_next_id = 1;

static void Log(const char *fmt, ...) {
  time_t t = time(NULL);
  char ts[16];
  strftime(ts, sizeof(ts), "%H:%M:%S", localtime(&t));
  printf("[%s] ", ts);
  va_list va;
  va_start(va, fmt);
  vprintf(fmt, va);
  va_end(va);
  printf("\n");
  fflush(stdout);
}

static void FlushSend(Client *c) {
  while (c->send_len) {
    int n = send(c->sock, (const char *)c->send_buf, (int)c->send_len, 0);
    if (n < 0) {
      if (!SockWouldBlock())
        c->dead = true;
      return;
    }
    memmove(c->send_buf, c->send_buf + n, c->send_len - n);
    c->send_len -= n;
  }
}

static void SendRaw(Client *c, const uint8_t *data, size_t n) {
  if (c->dead || n == 0)
    return;
  if (c->send_len + n > SEND_BUF_SIZE) {
    Log("%s is not reading fast enough, disconnecting", c->name[0] ? c->name : "client");
    c->dead = true;
    return;
  }
  memcpy(c->send_buf + c->send_len, data, n);
  c->send_len += n;
  FlushSend(c);
}

// Sends to every logged-in client except |except| (may be NULL).
static void Broadcast(const uint8_t *data, size_t n, const Client *except) {
  for (int i = 0; i < MAX_CLIENTS; i++) {
    Client *o = &g_clients[i];
    if (o->sock != SOCK_INVALID && o->logged_in && o != except)
      SendRaw(o, data, n);
  }
}

static Client *FindById(uint16_t id) {
  for (int i = 0; i < MAX_CLIENTS; i++)
    if (g_clients[i].sock != SOCK_INVALID && g_clients[i].logged_in && g_clients[i].id == id)
      return &g_clients[i];
  return NULL;
}

static size_t BuildJoin(uint8_t *buf, const Client *c) {
  NetWriter w = NetW_Begin(buf, NET_MAX_PACKET, kS2C_Join);
  NetW_U16(&w, c->id);
  NetW_String(&w, c->name);
  return NetW_End(&w, buf);
}

static size_t BuildState(uint8_t *buf, const Client *c) {
  NetWriter w = NetW_Begin(buf, NET_MAX_PACKET, kS2C_State);
  NetW_U16(&w, c->id);
  NetW_PlayerState(&w, &c->state);
  return NetW_End(&w, buf);
}

static void SendLoginError(Client *c, const char *msg) {
  uint8_t buf[NET_MAX_PACKET];
  NetWriter w = NetW_Begin(buf, sizeof(buf), kS2C_LoginError);
  NetW_String(&w, msg);
  SendRaw(c, buf, NetW_End(&w, buf));
  Log("login refused: %s", msg);
}

static bool NamesEqual(const char *a, const char *b) {
  for (; *a && *b; a++, b++)
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
      return false;
  return *a == *b;
}

static void HandleLogin(Client *c, NetReader *r) {
  if (c->logged_in)
    return;
  unsigned version = NetR_U8(r);
  char name[64];
  NetR_String(r, name, sizeof(name));
  if (!r->ok)
    return;
  if (version != NET_PROTOCOL_VERSION) {
    SendLoginError(c, "Client and server versions differ.");
    c->dead = true;
    return;
  }
  if (!NetIsValidName(name)) {
    SendLoginError(c, "Invalid name: use 1-15 letters, digits, space, _ or -.");
    c->dead = true;
    return;
  }
  for (int i = 0; i < MAX_CLIENTS; i++) {
    Client *o = &g_clients[i];
    if (o->sock != SOCK_INVALID && o->logged_in && NamesEqual(o->name, name)) {
      SendLoginError(c, "That name is already online.");
      c->dead = true;
      return;
    }
  }
  strcpy(c->name, name);
  c->id = g_next_id++;
  if (g_next_id == 0) g_next_id = 1;
  c->logged_in = true;

  uint8_t buf[NET_MAX_PACKET];
  NetWriter w = NetW_Begin(buf, sizeof(buf), kS2C_Welcome);
  NetW_U16(&w, c->id);
  SendRaw(c, buf, NetW_End(&w, buf));

  // Tell the newcomer who is already here, and everyone else about the newcomer.
  for (int i = 0; i < MAX_CLIENTS; i++) {
    Client *o = &g_clients[i];
    if (o == c || o->sock == SOCK_INVALID || !o->logged_in)
      continue;
    SendRaw(c, buf, BuildJoin(buf, o));
    if (o->has_state)
      SendRaw(c, buf, BuildState(buf, o));
  }
  Broadcast(buf, BuildJoin(buf, c), c);
  Log("%s logged in (id %d)", c->name, c->id);
}

static void HandleState(Client *c, NetReader *r) {
  NetPlayerState s;
  NetR_PlayerState(r, &s);
  if (!r->ok || !c->logged_in)
    return;
  c->state = s;
  c->has_state = true;
  uint8_t buf[NET_MAX_PACKET];
  Broadcast(buf, BuildState(buf, c), c);
}

static void HandleHit(Client *c, NetReader *r) {
  uint16_t target_id = NetR_U16(r);
  if (!r->ok || !c->logged_in || !c->has_state)
    return;
  Client *t = FindById(target_id);
  if (!t || t == c || !t->has_state)
    return;
  uint64_t now = NowMs();
  if (now - c->last_hit_ms < HIT_COOLDOWN_MS)
    return;
  if (c->state.map_key != t->state.map_key)
    return;
  int dx = (int)c->state.x - (int)t->state.x, dy = (int)c->state.y - (int)t->state.y;
  if (abs(dx) > HIT_MAX_DISTANCE || abs(dy) > HIT_MAX_DISTANCE)
    return;
  uint8_t sword = c->state.sword;
  if (sword == 0 || sword > 4 || t->state.health == 0)
    return;
  c->last_hit_ms = now;
  uint8_t amount = kSwordDamage[sword];

  uint8_t buf[NET_MAX_PACKET];
  NetWriter w = NetW_Begin(buf, sizeof(buf), kS2C_Damage);
  NetW_U16(&w, t->id);
  NetW_U16(&w, c->id);
  NetW_U8(&w, amount);
  NetW_U16(&w, c->state.x);
  NetW_U16(&w, c->state.y);
  SendRaw(t, buf, NetW_End(&w, buf));
  Log("%s hit %s for %d", c->name, t->name, amount);
}

static void HandlePacket(Client *c, const uint8_t *payload, size_t n) {
  NetReader r = { payload + 1, payload + n, 1 };
  switch (payload[0]) {
  case kC2S_Login: HandleLogin(c, &r); break;
  case kC2S_State: HandleState(c, &r); break;
  case kC2S_Hit: HandleHit(c, &r); break;
  default: break;  // unknown opcode: ignore, keeps older servers compatible with newer clients
  }
}

static void ReadFromClient(Client *c) {
  int n = recv(c->sock, (char *)c->recv_buf + c->recv_len, (int)(RECV_BUF_SIZE - c->recv_len), 0);
  if (n == 0 || (n < 0 && !SockWouldBlock())) {
    c->dead = true;
    return;
  }
  if (n < 0)
    return;
  c->recv_len += n;
  size_t pos = 0;
  while (c->recv_len - pos >= 2) {
    size_t size = c->recv_buf[pos] | c->recv_buf[pos + 1] << 8;
    if (size == 0 || size > NET_MAX_PACKET) {
      c->dead = true;  // malformed stream
      return;
    }
    if (c->recv_len - pos - 2 < size)
      break;
    HandlePacket(c, c->recv_buf + pos + 2, size);
    pos += 2 + size;
  }
  memmove(c->recv_buf, c->recv_buf + pos, c->recv_len - pos);
  c->recv_len -= pos;
}

static void DropClient(Client *c) {
  if (c->logged_in) {
    Log("%s logged out", c->name);
    uint8_t buf[NET_MAX_PACKET];
    NetWriter w = NetW_Begin(buf, sizeof(buf), kS2C_Leave);
    NetW_U16(&w, c->id);
    size_t n = NetW_End(&w, buf);
    c->logged_in = false;
    Broadcast(buf, n, c);
  }
  sock_close(c->sock);
  memset(c, 0, sizeof(*c));
  c->sock = SOCK_INVALID;
}

static void AcceptClient(sock_t listener) {
  struct sockaddr_in addr;
  socklen_t len = sizeof(addr);
  sock_t s = accept(listener, (struct sockaddr *)&addr, &len);
  if (s == SOCK_INVALID)
    return;
  for (int i = 0; i < MAX_CLIENTS; i++) {
    Client *c = &g_clients[i];
    if (c->sock == SOCK_INVALID) {
      memset(c, 0, sizeof(*c));
      c->sock = s;
      SockSetNonBlocking(s);
      int one = 1;
      setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
      return;
    }
  }
  Log("server full, refusing a connection");
  sock_close(s);
}

int main(int argc, char **argv) {
  int port = argc > 1 ? atoi(argv[1]) : NET_DEFAULT_PORT;
#ifdef _WIN32
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
    fprintf(stderr, "WSAStartup failed\n");
    return 1;
  }
#else
  signal(SIGPIPE, SIG_IGN);
#endif
  for (int i = 0; i < MAX_CLIENTS; i++)
    g_clients[i].sock = SOCK_INVALID;

  sock_t listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  int one = 1;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));
  struct sockaddr_in addr = { 0 };
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons((uint16_t)port);
  if (bind(listener, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(listener, 16) != 0) {
    fprintf(stderr, "Could not listen on port %d\n", port);
    return 1;
  }
  SockSetNonBlocking(listener);
  Log("zelda3 server listening on port %d (protocol %d)", port, NET_PROTOCOL_VERSION);

  for (;;) {
    fd_set rd, wr;
    FD_ZERO(&rd);
    FD_ZERO(&wr);
    FD_SET(listener, &rd);
    sock_t maxfd = listener;
    for (int i = 0; i < MAX_CLIENTS; i++) {
      Client *c = &g_clients[i];
      if (c->sock == SOCK_INVALID)
        continue;
      FD_SET(c->sock, &rd);
      if (c->send_len)
        FD_SET(c->sock, &wr);
      if (c->sock > maxfd)
        maxfd = c->sock;
    }
    struct timeval tv = { 1, 0 };
    if (select((int)maxfd + 1, &rd, &wr, NULL, &tv) < 0)
      continue;
    if (FD_ISSET(listener, &rd))
      AcceptClient(listener);
    for (int i = 0; i < MAX_CLIENTS; i++) {
      Client *c = &g_clients[i];
      if (c->sock == SOCK_INVALID)
        continue;
      if (FD_ISSET(c->sock, &rd))
        ReadFromClient(c);
      if (!c->dead && FD_ISSET(c->sock, &wr))
        FlushSend(c);
    }
    for (int i = 0; i < MAX_CLIENTS; i++)
      if (g_clients[i].sock != SOCK_INVALID && g_clients[i].dead)
        DropClient(&g_clients[i]);
  }
}
