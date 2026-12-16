// Online multiplayer: connects to the zelda3 server, shares this player's Link with the
// others and shows theirs. Everything is a no-op when no server is configured.
#pragma once
#include "types.h"

// |server| is "host" or "host:port"; NULL or "" turns multiplayer off.
void Mp_Init(const char *server, const char *name);
void Mp_Shutdown(void);
// Call right before ZeldaRunFrame: handles network input.
void Mp_BeforeFrame(void);
// Call right after ZeldaRunFrame: publishes this frame's Link.
void Mp_AfterFrame(void);
// Draws the other players and the names on top of the finished frame (ARGB8888 pixels).
void Mp_DrawOverlay(uint8 *pixels, int pitch, int snes_width, int snes_height, int render_scale);
