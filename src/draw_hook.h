#pragma once

// Watches the game's draws in the GPU backend; see draw_hook.cpp.
void NbaDrawHookStart();

#include <cstdint>
#include <vector>

// A player's three draws as the game last made them - jersey, body, shoes (vertex shaders
// 277BACA6, 6FF5AADC, AE41D5B3) - with what their shaders were given:
// - vs: vertex constants c192..c203 (c196..c199 view-projection, c200..c202 the normal into the
//   lighting's space: n' = n.x c200 + n.y c201 + n.z c202);
// - ps: pixel constants c192..c203, and c255; ps_bools: b128..b159 (b128 cube map, b129 arched name);
// - fetch: texture fetch constants tf0..tf4 (tf1 the picture, tf2 the matcap; the jersey's tf3
//   name and tf4 number - render targets the game draws at the match's start, only in the GPU's
//   memory).
// The pixel shaders, decoded (RUNTIME_FINDINGS.md): colour = albedo * matcap.rgb + (sat(n.L1) C1 +
// sat(n.L2) C2) * matcap.a, C1 = c193, C2 = c194; L1, L2 = jersey c201, c202; body c197, c198;
// shoes c199, c200.
struct NbaPlayerPartDraw {
  bool seen = false;
  float vs[12][4] = {}, ps[12][4] = {}, ps255[4] = {};
  uint32_t ps_bools = 0;
  uint32_t fetch[5][6] = {};
  const float* Vs(int c) const { return vs[c - 192]; }
  const float* Ps(int c) const { return ps[c - 192]; }
};
struct NbaPlayerDraws {
  uint32_t body_texture = 0;   // physical address: whose they are (player_swap knows)
  NbaPlayerPartDraw part[3];   // jersey, body, shoes
};
// The latest seen for each body texture (any thread).
std::vector<NbaPlayerDraws> NbaPlayerDrawsSeen();

// The ball in play, where the game last drew it (its draw, vertex shader BD05FF08: c195 the
// translation of its world matrix - feet, the court's middle at 0), false if not drawn in the last
// quarter second (menus, replays' cuts). Any thread.
bool NbaBallPosition(float out[3]);
