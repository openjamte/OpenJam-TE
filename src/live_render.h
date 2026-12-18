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
