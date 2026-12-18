// NBA JAM: On Fire Edition - a renderer of our own for the players (prototype). See
// live_render.cpp.

#pragma once

namespace rex::ui { class ImmediateDrawer; }

// Every frame, from the overlay's draw (the UI thread).
void NbaLiveRenderDraw();
// For the players' kit pictures (the atlas texture).
void NbaLiveRenderSetDrawer(rex::ui::ImmediateDrawer* drawer);

void NbaLiveRenderSet(bool on);
// For the GPU backend's draw hook (src/draw_hook.cpp): 0 the game's players as they are,
// 1 ours in place of the game's, 2 ours as well as the game's (tests, or not hiding the game's).
int NbaLiveRenderPassMode();
bool NbaLiveRenderOn();
void NbaLiveRenderCullFlip();
void NbaLiveRenderHideGame(bool hide);
bool NbaLiveRenderHidesGame();
// The show around our players (in the game's pass, Vulkan): the light on them, smoke over the
// court, lasers from the roof. Saved with the panel's settings (live_render.*).
struct NbaLiveFx {
  // the light: a colour over the game's lighting (mostly its two rim lights), their strength
  float light[3] = {1, 1, 1};
  float rim = 1;
  // smoke: puffs from the floor up to a height (the rims are 13.4 up, the boards' tops ~17)
  bool smoke = true;
  float smoke_thick = 2.0f;    // opacity, 1 a light haze
  float smoke_height = 16;
  int smoke_amount = 200;      // puffs
  float smoke_size = 1;        // the puffs' size, x
  float smoke_speed = 1;       // the drift, x
  float smoke_colour[3] = {0.55f, 0.55f, 0.6f};
  // lasers: beams from rigs high over the court, sweeping, lighting spots on the floor
  bool lasers = true;
  int laser_count = 8;
  float laser_colour[3] = {0.1f, 1.0f, 0.25f};
  bool laser_rainbow = true;   // each its own colour, cycling
  float laser_width = 0.35f;
  float laser_bright = 1;
  float laser_speed = 1;
  // shadows: each player's, cast on the floor by lights over the court (soft where they overlap)
  bool shadows = false;           // (experimental: hard-edged, some grain)
  int shadow_lights = 4;
  float shadow_strength = 0.55f;  // how dark under a player, where all the lights' shadows meet
  float shadow_height = 60;       // the lights' height (lower: longer shadows)
  float shadow_spread = 1;        // how far apart the lights are, x
  // afterimages: a player's last few poses trailing him as glowing outlines (and a glow where his
  // head was), fading - when he dunks (0), in any jump (1), or whenever he moves fast (2)
  bool trails = true;
  int trail_when = 0;
  int trail_count = 5;           // ghosts
  int trail_gap = 2;             // the game's updates between them
  float trail_strength = 1;
  float trail_colour[3] = {1.0f, 0.45f, 0.1f};
  // on fire (the game's, or the EFFECTS page's): a flickering flame-coloured rim and a little heat
  // on the body, and afterimages all the while (orange; blue for team fire)
  bool fire_look = true;
  // particles: embers and sparks off a player on fire, sparks and confetti at a dunk, dust where
  // the dunker lands
  bool particles = true;
  float particle_amount = 1;   // 0..3
  int confetti = 1;            // 0 off, 1 at dunks, 2 falling all the time
  bool dust = true;
  // the court: the game's arena without its people (crowd, scorers, benches, cheerleaders, mascot)
  bool hide_crowd = false;
  // a street court: the arena gone too (stands, boards, scoreboards), a wire fence and a backdrop
  // (court.bin; with our players on: they're drawn in their pass)
  bool street = false;
};
// For the draw hook (any thread): the court's settings, without the lock
bool NbaLiveHideCrowd();
bool NbaLiveStreetCourt();
bool NbaCourtOwnFloor();   // the street court draws its own floor (the game's isn't drawn)
NbaLiveFx NbaLiveRenderFx();
void NbaLiveRenderSetFx(const NbaLiveFx& fx);
void NbaLiveRenderSettings(bool save);   // src/settings.cpp
void NbaLiveRenderFxPanel();             // the controls, in the camera panel
