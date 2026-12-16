// System headers first: the game's variables.h defines short macro names that clash with them.
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include "multiplayer.h"
#include "net_protocol.h"
#include "net_socket.h"
#include "zelda_rtl.h"
#include "variables.h"
#include "assets.h"
#include "sprite.h"
#include "snes/ppu.h"
#include <math.h>

#define MP_MAX_REMOTE 32
#define MP_RECONNECT_MS 3000
#define MP_STATE_EVERY_FRAMES 2       // 30 updates per second
#define MP_IDLE_STATE_EVERY_FRAMES 30 // while not in gameplay
#define MP_HIT_RETRY_MS 400           // don't report the same target twice within one swing

typedef struct RemotePlayer {
  bool active;
  bool has_state;
  uint16 id;
  char name[NET_NAME_MAX + 1];
  NetPlayerState state;
  uint32 next_hit_ms;
} RemotePlayer;

// A hit confirmed by the server, applied to our Link before the next frame.
static struct {
  bool pending;
  uint8 amount;
  uint16 attacker_x, attacker_y;
} g_damage;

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
  case kS2C_Damage: {
    uint16 target = NetR_U16(&r);
    NetR_U16(&r);  // attacker id
    uint8 amount = NetR_U8(&r);
    uint16 ax = NetR_U16(&r), ay = NetR_U16(&r);
    if (r.ok && target == g_mp.my_id) {
      g_damage.pending = true;
      g_damage.amount = amount;
      g_damage.attacker_x = ax;
      g_damage.attacker_y = ay;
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

// ---- PvP ----

// Our sword (or dash) hitbox, the same one the game tests against enemies, checked against
// every other player's body on our map. The server decides whether the hit counts.
static void Mp_DetectHits(void) {
  if (!Mp_InGameplay() || link_sword_type == 0 || link_sword_type > 4 || player_oam_y_offset == 0x80)
    return;
  SpriteHitBox hb;
  Player_SetupActionHitBox(&hb);
  if (hb.r8_xhi == 0x80)
    return;  // not swinging
  int ax = hb.r0_xlo | hb.r8_xhi << 8, ay = hb.r1_ylo | hb.r9_yhi << 8;
  int aw = hb.r2, ah = hb.r3;
  uint16 key = Mp_MapKey();
  uint32 now = SDL_GetTicks();
  for (int i = 0; i < MP_MAX_REMOTE; i++) {
    RemotePlayer *p = &g_remote[i];
    if (!p->active || !p->has_state || p->state.map_key != key || p->state.health == 0)
      continue;
    // A Link-sized body box, like the 16x16 box used for most enemies.
    int tx = p->state.x + 2, ty = p->state.y, tw = 12, th = 16;
    if (ax >= tx + tw || tx >= ax + aw || ay >= ty + th || ty >= ay + ah)
      continue;
    if ((int32)(now - p->next_hit_ms) < 0)
      continue;
    p->next_hit_ms = now + MP_HIT_RETRY_MS;
    uint8 buf[NET_MAX_PACKET];
    NetWriter w = NetW_Begin(buf, sizeof(buf), kC2S_Hit);
    NetW_U16(&w, p->id);
    Mp_Send(buf, NetW_End(&w, buf));
  }
}

// Same effect as an enemy touching Link (Sprite_AttemptDamageToLinkPlusRecoil): knocked back
// away from the attacker, briefly stunned, then the game's own damage handling takes over.
static void Mp_ApplyPendingDamage(void) {
  if (!g_damage.pending)
    return;
  g_damage.pending = false;
  if (!Mp_InGameplay() || submodule_index != 0 || countdown_for_blink || link_disable_sprite_damage ||
      link_health_current == 0)
    return;  // in a transition, or still invulnerable from the last hit
  int dx = (int)link_x_coord - g_damage.attacker_x, dy = (int)link_y_coord - g_damage.attacker_y;
  double len = sqrt((double)dx * dx + (double)dy * dy);
  int vx = 0, vy = 24;
  if (len >= 1) {
    vx = (int)(dx * 24 / len);
    vy = (int)(dy * 24 / len);
  }
  link_actual_vel_x = (uint8)(int8)vx;
  link_actual_vel_y = (uint8)(int8)vy;
  g_ram[0xc7] = link_actual_vel_z = 12;
  link_z_coord = 0;
  link_incapacitated_timer = 19;
  link_auxiliary_state = 1;
  link_give_damage = g_damage.amount;
}

// ---- drawing ----

// 5x7 font for ASCII 0x20..0x7e, one byte per column, bit 0 = top row (bit 7 = descender).
static const uint8 kFont5x7[95][5] = {
  {0x00,0x00,0x00,0x00,0x00}, {0x00,0x00,0x5f,0x00,0x00}, {0x00,0x07,0x00,0x07,0x00}, {0x14,0x7f,0x14,0x7f,0x14},
  {0x24,0x2a,0x7f,0x2a,0x12}, {0x23,0x13,0x08,0x64,0x62}, {0x36,0x49,0x56,0x20,0x50}, {0x00,0x08,0x07,0x03,0x00},
  {0x00,0x1c,0x22,0x41,0x00}, {0x00,0x41,0x22,0x1c,0x00}, {0x2a,0x1c,0x7f,0x1c,0x2a}, {0x08,0x08,0x3e,0x08,0x08},
  {0x00,0x80,0x70,0x30,0x00}, {0x08,0x08,0x08,0x08,0x08}, {0x00,0x00,0x60,0x60,0x00}, {0x20,0x10,0x08,0x04,0x02},
  {0x3e,0x51,0x49,0x45,0x3e}, {0x00,0x42,0x7f,0x40,0x00}, {0x72,0x49,0x49,0x49,0x46}, {0x21,0x41,0x49,0x4d,0x33},
  {0x18,0x14,0x12,0x7f,0x10}, {0x27,0x45,0x45,0x45,0x39}, {0x3c,0x4a,0x49,0x49,0x31}, {0x41,0x21,0x11,0x09,0x07},
  {0x36,0x49,0x49,0x49,0x36}, {0x46,0x49,0x49,0x29,0x1e}, {0x00,0x00,0x14,0x00,0x00}, {0x00,0x40,0x34,0x00,0x00},
  {0x00,0x08,0x14,0x22,0x41}, {0x14,0x14,0x14,0x14,0x14}, {0x00,0x41,0x22,0x14,0x08}, {0x02,0x01,0x59,0x09,0x06},
  {0x3e,0x41,0x5d,0x59,0x4e}, {0x7c,0x12,0x11,0x12,0x7c}, {0x7f,0x49,0x49,0x49,0x36}, {0x3e,0x41,0x41,0x41,0x22},
  {0x7f,0x41,0x41,0x41,0x3e}, {0x7f,0x49,0x49,0x49,0x41}, {0x7f,0x09,0x09,0x09,0x01}, {0x3e,0x41,0x41,0x51,0x73},
  {0x7f,0x08,0x08,0x08,0x7f}, {0x00,0x41,0x7f,0x41,0x00}, {0x20,0x40,0x41,0x3f,0x01}, {0x7f,0x08,0x14,0x22,0x41},
  {0x7f,0x40,0x40,0x40,0x40}, {0x7f,0x02,0x1c,0x02,0x7f}, {0x7f,0x04,0x08,0x10,0x7f}, {0x3e,0x41,0x41,0x41,0x3e},
  {0x7f,0x09,0x09,0x09,0x06}, {0x3e,0x41,0x51,0x21,0x5e}, {0x7f,0x09,0x19,0x29,0x46}, {0x26,0x49,0x49,0x49,0x32},
  {0x03,0x01,0x7f,0x01,0x03}, {0x3f,0x40,0x40,0x40,0x3f}, {0x1f,0x20,0x40,0x20,0x1f}, {0x3f,0x40,0x38,0x40,0x3f},
  {0x63,0x14,0x08,0x14,0x63}, {0x03,0x04,0x78,0x04,0x03}, {0x61,0x59,0x49,0x4d,0x43}, {0x00,0x7f,0x41,0x41,0x41},
  {0x02,0x04,0x08,0x10,0x20}, {0x00,0x41,0x41,0x41,0x7f}, {0x04,0x02,0x01,0x02,0x04}, {0x40,0x40,0x40,0x40,0x40},
  {0x00,0x03,0x07,0x08,0x00}, {0x20,0x54,0x54,0x78,0x40}, {0x7f,0x28,0x44,0x44,0x38}, {0x38,0x44,0x44,0x44,0x28},
  {0x38,0x44,0x44,0x28,0x7f}, {0x38,0x54,0x54,0x54,0x18}, {0x00,0x08,0x7e,0x09,0x02}, {0x18,0xa4,0xa4,0x9c,0x78},
  {0x7f,0x08,0x04,0x04,0x78}, {0x00,0x44,0x7d,0x40,0x00}, {0x20,0x40,0x40,0x3d,0x00}, {0x7f,0x10,0x28,0x44,0x00},
  {0x00,0x41,0x7f,0x40,0x00}, {0x7c,0x04,0x78,0x04,0x78}, {0x7c,0x08,0x04,0x04,0x78}, {0x38,0x44,0x44,0x44,0x38},
  {0xfc,0x18,0x24,0x24,0x18}, {0x18,0x24,0x24,0x18,0xfc}, {0x7c,0x08,0x04,0x04,0x08}, {0x48,0x54,0x54,0x54,0x24},
  {0x04,0x04,0x3f,0x44,0x24}, {0x3c,0x40,0x40,0x20,0x7c}, {0x1c,0x20,0x40,0x20,0x1c}, {0x3c,0x40,0x30,0x40,0x3c},
  {0x44,0x28,0x10,0x28,0x44}, {0x4c,0x90,0x90,0x90,0x7c}, {0x44,0x64,0x54,0x4c,0x44}, {0x00,0x08,0x36,0x41,0x00},
  {0x00,0x00,0x77,0x00,0x00}, {0x00,0x41,0x36,0x08,0x00}, {0x02,0x01,0x02,0x04,0x02},
};

// The finished frame, in SNES pixels; |x0| is the column where SNES x = 0 lands (widescreen).
typedef struct Canvas {
  uint8 *pixels;
  int pitch, width, height, scale, x0;
} Canvas;

static void Canvas_Put(const Canvas *c, int x, int y, uint32 color) {
  if (x < 0 || y < 0 || x >= c->width || y >= c->height)
    return;
  for (int sy = 0; sy < c->scale; sy++) {
    uint32 *row = (uint32 *)(c->pixels + (size_t)(y * c->scale + sy) * c->pitch);
    for (int sx = 0; sx < c->scale; sx++)
      row[x * c->scale + sx] = color;
  }
}

static int Mp_TextWidth(const char *s) {
  int n = (int)strlen(s);
  return n ? n * 6 - 1 : 0;
}

// Text with a 1 pixel black outline, top-left at (x, y) in canvas pixels.
static void Mp_DrawText(const Canvas *c, int x, int y, const char *s, uint32 color) {
  for (int pass = 0; pass < 2; pass++) {
    int cx = x;
    for (const char *p = s; *p; p++, cx += 6) {
      unsigned ch = (unsigned char)*p;
      const uint8 *glyph = kFont5x7[(ch >= 0x20 && ch <= 0x7e ? ch : '?') - 0x20];
      for (int col = 0; col < 5; col++) {
        for (int row = 0; row < 8; row++) {
          if (!(glyph[col] >> row & 1))
            continue;
          if (pass == 0) {
            for (int oy = -1; oy <= 1; oy++)
              for (int ox = -1; ox <= 1; ox++)
                Canvas_Put(c, cx + col + ox, y + row + oy, 0xff000000);
          } else {
            Canvas_Put(c, cx + col, y + row, color);
          }
        }
      }
    }
  }
}

static uint32 Mp_SpriteColor(int cgram_index) {
  Ppu *ppu = g_zenv.ppu;
  uint16 c = ppu->cgram[cgram_index];
  return 0xff000000 | ppu->brightnessMult[c & 0x1f] << 16 |
         ppu->brightnessMult[(c >> 5) & 0x1f] << 8 | ppu->brightnessMult[(c >> 10) & 0x1f];
}

// Draws another player's Link with the same tile/palette rules as the SNES PPU. Body tiles come
// from that player's own Link graphics; the rest (sword, shield, shadow) from our sprite VRAM.
static void Mp_DrawLinkSprite(const Canvas *cv, const NetPlayerState *s, int sx, int sy) {
  Ppu *ppu = g_zenv.ppu;
  static uint16 tiles[0x1000];  // name table 0: 256 tiles of 16 words
  for (int i = 0; i < 0x1000; i++)
    tiles[i] = ppu->vram[(ppu->objTileAdr1 + i) & 0x7fff];
  // Same layout as NMI_DoUpdates: where each body graphics chunk lands, and its size in bytes.
  static const uint16 kBodyDst[6] = { 0x100, 0x120, 0x140, 0x000, 0x020, 0x040 };
  static const uint16 kBodyBytes[6] = { 0x40, 0x40, 0x20, 0x40, 0x40, 0x20 };
  for (int k = 0; k < 6; k++) {
    uint32 src = (uint32)s->body_gfx[k] - 0x8000;
    if (s->body_gfx[k] >= 0x8000 && src + kBodyBytes[k] <= 0x7000)
      memcpy(&tiles[kBodyDst[k]], &kLinkGraphics[src], kBodyBytes[k]);
  }
  // Lower OAM index is drawn on top, so paint from the last entry to the first.
  for (int i = s->num_oam - 1; i >= 0; i--) {
    const NetOamEntry *e = &s->oam[i];
    int size = e->big ? 16 : 8;
    int pal = 0x80 + 16 * ((e->attr >> 1) & 7);
    bool hflip = e->attr & 0x40, vflip = e->attr & 0x80;
    for (int row = 0; row < size; row++) {
      int ur = vflip ? size - 1 - row : row;
      for (int col = 0; col < size; col++) {
        int uc = hflip ? size - 1 - col : col;
        int t = ((((e->tile >> 4) + (ur >> 3)) << 4) | (((e->tile & 0xf) + (uc >> 3)) & 0xf)) & 0xff;
        int w = t * 16 + (ur & 7);
        uint32 plane;
        if (e->attr & 1)
          plane = ppu->vram[(ppu->objTileAdr2 + w) & 0x7fff] | ppu->vram[(ppu->objTileAdr2 + w + 8) & 0x7fff] << 16;
        else
          plane = tiles[w & 0xfff] | tiles[(w + 8) & 0xfff] << 16;
        uint32 bits = plane >> (7 - (uc & 7));
        int pixel = (bits & 1) | (bits >> 7 & 2) | (bits >> 14 & 4) | (bits >> 21 & 8);
        if (pixel)
          Canvas_Put(cv, cv->x0 + sx + e->dx + col, sy + e->dy + row, Mp_SpriteColor(pal + pixel));
      }
    }
  }
}

// Name centered above a Link whose on-screen position is (sx, sy).
static void Mp_DrawName(const Canvas *cv, const NetPlayerState *s, int sx, int sy, const char *name, uint32 color) {
  int top = s->num_oam ? 127 : -8;  // highest sprite edge; the sword can reach far above
  for (int i = 0; i < s->num_oam; i++)
    if (s->oam[i].dy > -24)
      top = IntMin(top, s->oam[i].dy);
  if (top == 127)
    top = -8;
  Mp_DrawText(cv, cv->x0 + sx + 8 - Mp_TextWidth(name) / 2, sy + top - 10, name, color);
}

void Mp_DrawOverlay(uint8 *pixels, int pitch, int snes_width, int snes_height, int render_scale) {
  if (g_mp.conn == kMpOff || !pixels)
    return;
  Canvas cv = { pixels, pitch, snes_width, snes_height, render_scale, (snes_width - 256) / 2 };

  if (!g_mp.logged_in) {
    char msg[80];
    if (g_mp.login_refused)
      snprintf(msg, sizeof(msg), "Online: login recusado (veja o console)");
    else
      snprintf(msg, sizeof(msg), "Online: conectando a %s:%d...", g_mp.host, g_mp.port);
    Mp_DrawText(&cv, cv.x0 + 4, snes_height - 12, msg, 0xffffd060);
    return;
  }
  uint16 key = Mp_MapKey();
  if (!key || g_zenv.ppu->forcedBlank)
    return;
  for (int i = 0; i < MP_MAX_REMOTE; i++) {
    RemotePlayer *p = &g_remote[i];
    if (!p->active || !p->has_state || p->state.map_key != key)
      continue;
    int sx = (int16)(p->state.x - BG2HOFS_copy2);
    int sy = (int16)(p->state.y - BG2VOFS_copy2);
    if (sx < -cv.x0 - 48 || sx > 256 + cv.x0 + 32 || sy < -48 || sy > snes_height + 32)
      continue;
    Mp_DrawLinkSprite(&cv, &p->state, sx, sy);
    Mp_DrawName(&cv, &p->state, sx, sy, p->name, 0xffffffff);
  }
  // Our own name, so everyone sees the same thing on screen.
  Mp_DrawName(&cv, &g_mp.local, (int16)(link_x_coord - BG2HOFS_copy2), (int16)(link_y_coord - BG2VOFS_copy2),
              g_mp.name, 0xffa0ffa0);
}

// ---- per-frame entry points ----

void Mp_BeforeFrame(void) {
  if (g_mp.conn == kMpOff)
    return;
  Mp_UpdateConnection();
  Mp_Receive();
  Mp_ApplyPendingDamage();
}

void Mp_AfterFrame(void) {
  if (g_mp.conn == kMpOff)
    return;
  g_mp.frame++;
  Mp_SnapshotLocal(&g_mp.local);
  if (g_mp.logged_in) {
    Mp_SendState();
    Mp_DetectHits();
  }
  Mp_Flush();
}
