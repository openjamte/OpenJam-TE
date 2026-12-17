// NBA JAM: On Fire Edition - a renderer of our own for the players (prototype). See
// live_render.cpp.

#pragma once

// Every frame, from the overlay's draw (the UI thread).
void NbaLiveRenderDraw();

void NbaLiveRenderSet(bool on);
bool NbaLiveRenderOn();
void NbaLiveRenderCullFlip();
void NbaLiveRenderHideGame(bool hide);
bool NbaLiveRenderHidesGame();
