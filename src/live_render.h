// NBA JAM: On Fire Edition - a renderer of our own for the players (prototype). See
// live_render.cpp.

#pragma once

namespace rex::ui { class ImmediateDrawer; }

// Every frame, from the overlay's draw (the UI thread).
void NbaLiveRenderDraw();
// For the players' kit pictures (the atlas texture).
void NbaLiveRenderSetDrawer(rex::ui::ImmediateDrawer* drawer);

void NbaLiveRenderSet(bool on);
bool NbaLiveRenderOn();
void NbaLiveRenderCullFlip();
void NbaLiveRenderHideGame(bool hide);
bool NbaLiveRenderHidesGame();
