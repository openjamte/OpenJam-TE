#pragma once

// Watches the game's draws in the GPU backend; see draw_hook.cpp.
void NbaDrawHookStart();

#include <cstdint>
#include <vector>

// How the game letters a player's jersey, from its jersey draw (pixel shader ECE221FD): his name
// and number textures (render targets the game draws at the match's start - their pixels are
// only in the GPU's memory) and where on the jersey's UVs they go. body_texture: the body
// texture of the draw after it (his body - how to tell whose jersey it is).
struct NbaJerseyLettering {
  uint32_t body_texture = 0;   // physical address
  uint32_t name_fetch[6] = {}, number_fetch[6] = {};   // texture fetch constants 3 and 4
  float c195[4] = {}, c196[4] = {}, c197[4] = {}, c198[4] = {};   // the shader's placement constants
  bool arched = false;         // b129: the name on an arc (c196: its centre), else straight
};
// The latest seen for each body texture (any thread).
std::vector<NbaJerseyLettering> NbaJerseyLetterings();
