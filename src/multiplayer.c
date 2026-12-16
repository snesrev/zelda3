// System headers first: the game's variables.h defines short macro names that clash with them.
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include "multiplayer.h"
#include "net_protocol.h"
#include "net_socket.h"
#include "zelda_rtl.h"
#include "variables.h"
#include "snes/ppu.h"

#define MP_MAX_REMOTE 32
#define MP_RECONNECT_MS 3000
#define MP_STATE_EVERY_FRAMES 2       // 30 updates per second
#define MP_IDLE_STATE_EVERY_FRAMES 30 // while not in gameplay

typedef struct RemotePlayer {
  bool active;
  bool has_state;
  uint16 id;
  char name[NET_NAME_MAX + 1];
  NetPlayerState state;
} RemotePlayer;

enum { kMpOff, kMpDisconnected, kMpConnecting, kMpConnected };

static struct {
  int conn;
  char host[128];
  int port;
  char name[NET_NAME_MAX + 1];
  NetSock sock;
  uint32 next_connect_ms;
  bool logged_in;
  bool login_refused;
  uint16 my_id;
  uint8 recv_buf[NET_MAX_PACKET * 8];
  size_t recv_len;
  uint8 send_buf[16 * 1024];
  size_t send_len;
  uint32 frame;
  uint16 last_sent_map_key;
  NetPlayerState local;  // this frame's snapshot of our Link
} g_mp;

static RemotePlayer g_remote[MP_MAX_REMOTE];

// ---- game state helpers ----

static bool Mp_InGameplay(void) {
  return main_module_index == 7 || main_module_index == 9;  // dungeon / overworld
}

// Players see each other only with the same key. Overworld coordinates are global per world,
// dungeon coordinates are shared by the rooms of the underworld grid, so key by room there.
static uint16 Mp_MapKey(void) {
  if (!Mp_InGameplay())
    return 0;
  if (player_is_indoors)
    return 0x2000 | (dungeon_room_index & 0x1ff);
  return 0x1000 | (overworld_area_index & 0xc0);
}

// ---- connection ----

static void Mp_Disconnect(const char *why) {
  if (g_mp.sock != NETSOCK_INVALID)
    NetSock_Close(g_mp.sock);
  g_mp.sock = NETSOCK_INVALID;
  if (g_mp.conn == kMpConnected)
    printf("[multiplayer] disconnected: %s\n", why);
  g_mp.conn = kMpDisconnected;
  g_mp.logged_in = false;
  g_mp.recv_len = g_mp.send_len = 0;
  g_mp.next_connect_ms = SDL_GetTicks() + MP_RECONNECT_MS;
  memset(g_remote, 0, sizeof(g_remote));
}

static void Mp_Flush(void) {
  while (g_mp.send_len) {
    int n = NetSock_Send(g_mp.sock, g_mp.send_buf, g_mp.send_len);
    if (n < 0) {
      Mp_Disconnect("send failed");
      return;
    }
    if (n == 0)
      return;
    memmove(g_mp.send_buf, g_mp.send_buf + n, g_mp.send_len - n);
    g_mp.send_len -= n;
  }
}

static void Mp_Send(const uint8 *data, size_t n) {
  if (g_mp.conn != kMpConnected || n == 0)
    return;
  if (g_mp.send_len + n > sizeof(g_mp.send_buf)) {
    Mp_Disconnect("send buffer full");
    return;
  }
  memcpy(g_mp.send_buf + g_mp.send_len, data, n);
  g_mp.send_len += n;
  Mp_Flush();
}

void Mp_Init(const char *server, const char *name) {
  memset(&g_mp, 0, sizeof(g_mp));
  g_mp.sock = NETSOCK_INVALID;
  g_mp.conn = kMpOff;
  if (!server || !server[0])
    return;
  snprintf(g_mp.host, sizeof(g_mp.host), "%s", server);
  g_mp.port = NET_DEFAULT_PORT;
  char *colon = strrchr(g_mp.host, ':');
  if (colon) {
    *colon = 0;
    g_mp.port = atoi(colon + 1);
  }
  snprintf(g_mp.name, sizeof(g_mp.name), "%s", name && name[0] ? name : "Link");
  if (!NetIsValidName(g_mp.name)) {
    fprintf(stderr, "[multiplayer] invalid name '%s': use 1-15 letters, digits, space, _ or -\n", g_mp.name);
    return;
  }
  g_mp.conn = kMpDisconnected;
  printf("[multiplayer] server %s:%d, name %s\n", g_mp.host, g_mp.port, g_mp.name);
}

void Mp_Shutdown(void) {
  if (g_mp.conn != kMpOff)
    Mp_Disconnect("shutdown");
  g_mp.conn = kMpOff;
}

static void Mp_UpdateConnection(void) {
  if (g_mp.conn == kMpDisconnected && !g_mp.login_refused &&
      (int32)(SDL_GetTicks() - g_mp.next_connect_ms) >= 0) {
    g_mp.sock = NetSock_StartConnect(g_mp.host, g_mp.port);
    if (g_mp.sock == NETSOCK_INVALID) {
      g_mp.next_connect_ms = SDL_GetTicks() + MP_RECONNECT_MS;
      return;
    }
    g_mp.conn = kMpConnecting;
  }
  if (g_mp.conn == kMpConnecting) {
    int r = NetSock_PollConnect(g_mp.sock);
    if (r < 0) {
      Mp_Disconnect("connect failed");
    } else if (r > 0) {
      g_mp.conn = kMpConnected;
      printf("[multiplayer] connected to %s:%d\n", g_mp.host, g_mp.port);
      uint8 buf[NET_MAX_PACKET];
      NetWriter w = NetW_Begin(buf, sizeof(buf), kC2S_Login);
      NetW_U8(&w, NET_PROTOCOL_VERSION);
      NetW_String(&w, g_mp.name);
      Mp_Send(buf, NetW_End(&w, buf));
    }
  }
}

// ---- incoming packets ----

static RemotePlayer *Mp_FindRemote(uint16 id, bool create) {
  RemotePlayer *free_slot = NULL;
  for (int i = 0; i < MP_MAX_REMOTE; i++) {
    if (g_remote[i].active && g_remote[i].id == id)
      return &g_remote[i];
    if (!g_remote[i].active && !free_slot)
      free_slot = &g_remote[i];
  }
  if (!create || !free_slot)
    return NULL;
  memset(free_slot, 0, sizeof(*free_slot));
  free_slot->active = true;
  free_slot->id = id;
  return free_slot;
}

static void Mp_HandlePacket(const uint8 *payload, size_t n) {
  NetReader r = { payload + 1, payload + n, 1 };
  switch (payload[0]) {
  case kS2C_Welcome:
    g_mp.my_id = NetR_U16(&r);
    g_mp.logged_in = r.ok;
    printf("[multiplayer] logged in as %s (id %d)\n", g_mp.name, g_mp.my_id);
    break;
  case kS2C_LoginError: {
    char msg[256];
    NetR_String(&r, msg, sizeof(msg));
    printf("[multiplayer] login refused: %s\n", msg);
    g_mp.login_refused = true;  // retrying would be refused again
    Mp_Disconnect("login refused");
    break;
  }
  case kS2C_Join: {
    uint16 id = NetR_U16(&r);
    char name[NET_NAME_MAX + 1];
    NetR_String(&r, name, sizeof(name));
    RemotePlayer *p = r.ok ? Mp_FindRemote(id, true) : NULL;
    if (p) {
      strcpy(p->name, name);
      printf("[multiplayer] %s joined\n", name);
    }
    break;
  }
  case kS2C_Leave: {
    RemotePlayer *p = Mp_FindRemote(NetR_U16(&r), false);
    if (p) {
      printf("[multiplayer] %s left\n", p->name);
      p->active = false;
    }
    break;
  }
  case kS2C_State: {
    uint16 id = NetR_U16(&r);
    NetPlayerState s;
    NetR_PlayerState(&r, &s);
    RemotePlayer *p = r.ok ? Mp_FindRemote(id, false) : NULL;
    if (p) {
      p->state = s;
      p->has_state = true;
    }
    break;
  }
  default:
    break;
  }
}

static void Mp_Receive(void) {
  while (g_mp.conn == kMpConnected) {
    int n = NetSock_Recv(g_mp.sock, g_mp.recv_buf + g_mp.recv_len, sizeof(g_mp.recv_buf) - g_mp.recv_len);
    if (n < 0) {
      Mp_Disconnect("connection closed");
      return;
    }
    if (n == 0)
      return;
    g_mp.recv_len += n;
    size_t pos = 0;
    while (g_mp.recv_len - pos >= 2) {
      size_t size = g_mp.recv_buf[pos] | g_mp.recv_buf[pos + 1] << 8;
      if (size == 0 || size > NET_MAX_PACKET) {
        Mp_Disconnect("bad packet");
        return;
      }
      if (g_mp.recv_len - pos - 2 < size)
        break;
      Mp_HandlePacket(g_mp.recv_buf + pos + 2, size);
      if (g_mp.conn != kMpConnected)
        return;
      pos += 2 + size;
    }
    memmove(g_mp.recv_buf, g_mp.recv_buf + pos, g_mp.recv_len - pos);
    g_mp.recv_len -= pos;
  }
}

// ---- outgoing state ----

// Captures our Link as drawn this frame: the 12 OAM slots Link owns, relative to Link's
// on-screen position, plus which Link graphics sit in the body tiles.
static void Mp_SnapshotLocal(NetPlayerState *s) {
  memset(s, 0, sizeof(*s));
  s->map_key = Mp_MapKey();
  s->x = link_x_coord;
  s->y = link_y_coord;
  s->dir = link_direction_facing;
  s->sword = link_sword_type <= 4 ? link_sword_type : 0;
  s->health = link_health_current;
  if (!s->map_key)
    return;
  s->body_gfx[0] = dma_source_addr_0;
  s->body_gfx[1] = dma_source_addr_1;
  s->body_gfx[2] = dma_source_addr_2;
  s->body_gfx[3] = dma_source_addr_3;
  s->body_gfx[4] = dma_source_addr_4;
  s->body_gfx[5] = dma_source_addr_5;

  Ppu *ppu = g_zenv.ppu;
  int link_sx = (int16)(link_x_coord - BG2HOFS_copy2);
  int link_sy = (int16)(link_y_coord - BG2VOFS_copy2);
  int first = (sort_sprites_offset_into_oam_buffer >> 2) & 0x7f;
  for (int k = 0; k < NET_MAX_LINK_OAM; k++) {
    int i = (first + k) & 0x7f;
    uint16 w0 = ppu->oam[i * 2], w1 = ppu->oam[i * 2 + 1];
    int high = ppu->oam[0x100 + (i >> 3)] >> ((i & 7) * 2) & 3;
    int y = w0 >> 8;
    if (y == 0xf0)
      continue;  // unused or hidden (e.g. blinking after damage)
    int x = (w0 & 0xff) | (high & 1) << 8;
    if (x >= 256 + ppu->extraLeftRight)
      x -= 512;
    int dx = x - link_sx;
    int dy = (int8)(uint8)(y - link_sy);
    if (dx < -64 || dx > 64)
      continue;
    NetOamEntry *e = &s->oam[s->num_oam++];
    e->dx = (int8)dx;
    e->dy = (int8)dy;
    e->tile = w1 & 0xff;
    e->attr = w1 >> 8;
    e->big = (high >> 1) & 1;
  }
}

static void Mp_SendState(void) {
  uint16 key = g_mp.local.map_key;
  int every = key ? MP_STATE_EVERY_FRAMES : MP_IDLE_STATE_EVERY_FRAMES;
  if (g_mp.frame % every != 0 && key == g_mp.last_sent_map_key)
    return;
  g_mp.last_sent_map_key = key;
  uint8 buf[NET_MAX_PACKET];
  NetWriter w = NetW_Begin(buf, sizeof(buf), kC2S_State);
  NetW_PlayerState(&w, &g_mp.local);
  Mp_Send(buf, NetW_End(&w, buf));
}

// ---- per-frame entry points ----

void Mp_BeforeFrame(void) {
  if (g_mp.conn == kMpOff)
    return;
  Mp_UpdateConnection();
  Mp_Receive();
}

void Mp_AfterFrame(void) {
  if (g_mp.conn == kMpOff)
    return;
  g_mp.frame++;
  Mp_SnapshotLocal(&g_mp.local);
  if (g_mp.logged_in)
    Mp_SendState();
  Mp_Flush();
}
