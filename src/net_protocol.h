// Wire protocol shared by the game client (src/multiplayer.c) and the server (server/server.c).
//
// Every packet: u16 size (little endian, counts the bytes after itself) | u8 opcode | payload.
// All multi-byte integers are little endian.
#pragma once
#include <stdint.h>
#include <string.h>

#define NET_PROTOCOL_VERSION 1
#define NET_DEFAULT_PORT 7171
#define NET_NAME_MAX 15          // characters, without the terminating zero
#define NET_MAX_PACKET 512
#define NET_MAX_LINK_OAM 12      // Link uses 12 OAM slots

// Client -> server
enum {
  kC2S_Login = 0x01,  // u8 version, u8 name_len, name bytes
  kC2S_State = 0x02,  // NetPlayerState
  kC2S_Hit   = 0x03,  // u16 target_id: my sword touched this player
};

// Server -> client
enum {
  kS2C_Welcome    = 0x81,  // u16 your_id
  kS2C_LoginError = 0x82,  // u8 len, message bytes
  kS2C_Join       = 0x83,  // u16 id, u8 name_len, name bytes
  kS2C_Leave      = 0x84,  // u16 id
  kS2C_State      = 0x85,  // u16 id, NetPlayerState
  kS2C_Damage     = 0x86,  // u16 target_id, u16 attacker_id, u8 amount, u16 attacker_x, u16 attacker_y
};

// One OAM entry of Link's sprite, relative to Link's on-screen position.
typedef struct NetOamEntry {
  int8_t dx, dy;
  uint8_t tile, attr;   // SNES OAM bytes 2 and 3
  uint8_t big;          // 1 = 16x16, 0 = 8x8
} NetOamEntry;

// Where a player is and what its Link looks like this frame.
typedef struct NetPlayerState {
  uint16_t map_key;        // players are only drawn for each other when this matches, see Mp_MapKey()
  uint16_t x, y;           // link_x_coord / link_y_coord (world coordinates)
  uint8_t dir;             // link_direction_facing
  uint8_t sword;           // link_sword_type (0 = no sword)
  uint8_t health;          // link_health_current
  uint16_t body_gfx[6];    // dma_source_addr_0..5: which Link graphics are in the body tiles
  uint8_t num_oam;
  NetOamEntry oam[NET_MAX_LINK_OAM];
} NetPlayerState;

// ---- byte writer / reader ----

typedef struct NetWriter { uint8_t *p, *end; int ok; } NetWriter;
typedef struct NetReader { const uint8_t *p, *end; int ok; } NetReader;

static inline void NetW_U8(NetWriter *w, unsigned v) {
  if (w->p + 1 > w->end) { w->ok = 0; return; }
  *w->p++ = (uint8_t)v;
}
static inline void NetW_U16(NetWriter *w, unsigned v) { NetW_U8(w, v & 0xff); NetW_U8(w, v >> 8 & 0xff); }
static inline void NetW_Bytes(NetWriter *w, const void *data, size_t n) {
  if (w->p + n > w->end) { w->ok = 0; return; }
  memcpy(w->p, data, n);
  w->p += n;
}
static inline unsigned NetR_U8(NetReader *r) {
  if (r->p + 1 > r->end) { r->ok = 0; return 0; }
  return *r->p++;
}
static inline unsigned NetR_U16(NetReader *r) { unsigned lo = NetR_U8(r); return lo | NetR_U8(r) << 8; }
static inline void NetR_Bytes(NetReader *r, void *data, size_t n) {
  if (r->p + n > r->end) { r->ok = 0; memset(data, 0, n); return; }
  memcpy(data, r->p, n);
  r->p += n;
}

// Starts a packet in |buf|; finish it with NetW_End.
static inline NetWriter NetW_Begin(uint8_t *buf, size_t size, unsigned opcode) {
  NetWriter w = { buf, buf + size, 1 };
  NetW_U16(&w, 0);
  NetW_U8(&w, opcode);
  return w;
}
// Patches the size field and returns the total packet length, or 0 if it did not fit.
static inline size_t NetW_End(NetWriter *w, uint8_t *buf) {
  if (!w->ok) return 0;
  size_t n = w->p - buf;
  buf[0] = (uint8_t)(n - 2);
  buf[1] = (uint8_t)((n - 2) >> 8);
  return n;
}

static inline void NetW_String(NetWriter *w, const char *s) {
  size_t n = strlen(s);
  if (n > 255) n = 255;
  NetW_U8(w, (unsigned)n);
  NetW_Bytes(w, s, n);
}
// Reads a length-prefixed string into |out| (size |cap|), truncating if needed.
static inline void NetR_String(NetReader *r, char *out, size_t cap) {
  size_t n = NetR_U8(r);
  uint8_t tmp[256];
  NetR_Bytes(r, tmp, n);
  if (n >= cap) n = cap - 1;
  memcpy(out, tmp, n);
  out[n] = 0;
}

static inline void NetW_PlayerState(NetWriter *w, const NetPlayerState *s) {
  NetW_U16(w, s->map_key);
  NetW_U16(w, s->x);
  NetW_U16(w, s->y);
  NetW_U8(w, s->dir);
  NetW_U8(w, s->sword);
  NetW_U8(w, s->health);
  for (int i = 0; i < 6; i++)
    NetW_U16(w, s->body_gfx[i]);
  unsigned n = s->num_oam > NET_MAX_LINK_OAM ? NET_MAX_LINK_OAM : s->num_oam;
  NetW_U8(w, n);
  for (unsigned i = 0; i < n; i++) {
    NetW_U8(w, (uint8_t)s->oam[i].dx);
    NetW_U8(w, (uint8_t)s->oam[i].dy);
    NetW_U8(w, s->oam[i].tile);
    NetW_U8(w, s->oam[i].attr);
    NetW_U8(w, s->oam[i].big);
  }
}

static inline void NetR_PlayerState(NetReader *r, NetPlayerState *s) {
  memset(s, 0, sizeof(*s));
  s->map_key = NetR_U16(r);
  s->x = NetR_U16(r);
  s->y = NetR_U16(r);
  s->dir = NetR_U8(r);
  s->sword = NetR_U8(r);
  s->health = NetR_U8(r);
  for (int i = 0; i < 6; i++)
    s->body_gfx[i] = NetR_U16(r);
  unsigned n = NetR_U8(r);
  if (n > NET_MAX_LINK_OAM) { r->ok = 0; return; }
  s->num_oam = n;
  for (unsigned i = 0; i < n; i++) {
    s->oam[i].dx = (int8_t)NetR_U8(r);
    s->oam[i].dy = (int8_t)NetR_U8(r);
    s->oam[i].tile = NetR_U8(r);
    s->oam[i].attr = NetR_U8(r);
    s->oam[i].big = NetR_U8(r);
  }
}

// A player name is 1..NET_NAME_MAX characters of letters, digits, space, '_' or '-',
// not starting or ending with a space.
static inline int NetIsValidName(const char *s) {
  size_t n = strlen(s);
  if (n == 0 || n > NET_NAME_MAX || s[0] == ' ' || s[n - 1] == ' ')
    return 0;
  for (size_t i = 0; i < n; i++) {
    char c = s[i];
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
          c == ' ' || c == '_' || c == '-'))
      return 0;
  }
  return 1;
}
