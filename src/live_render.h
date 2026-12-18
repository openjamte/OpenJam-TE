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
// The light on our players (in the game's pass): a colour over the game's lighting - its matcap
// and its two rim lights - and how strong the rim lights are. White and 1: the game's own.
void NbaLiveRenderLight(float rgb[3], float* rim);
void NbaLiveRenderSetLight(const float rgb[3], float rim);
// Smoke drifting low over the court (in the game's pass; on by default, NBAJAM_LIVE_SMOKE=0 off).
bool NbaLiveRenderSmoke();
void NbaLiveRenderSetSmoke(bool on);
float NbaLiveRenderSmokeThickness();   // 3 by default
void NbaLiveRenderSetSmokeThickness(float t);
