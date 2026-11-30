// NBA JAM: On Fire Edition - swapping a player for another during play. See player_swap.cpp.

#pragma once

namespace rex::ui { class ImmediateDrawer; }

void NbaPlayerSwapStart();                // the background worker (index, archives, surveys)
void NbaPlayerSwapAsk(int slot, int step);   // slot on court; step +1 / -1 through the team, 0 = back
void NbaPlayerSwapUi();                   // the panel's SWAP PLAYERS section
void NbaPlayerSwapPad(int what);          // pad: +1 next player for the marked one, 0 mark the next
void NbaPlayerSwapNote();                 // a moment's note on screen after a pad swap
void NbaPlayerSwapSetDrawer(rex::ui::ImmediateDrawer* drawer);   // for the faces' pictures
void NbaPlayerSwapFaces();                // the faces under the HUD's name bars (every frame)
void NbaPlayerSwapFacesUi();              // the panel's setting for them
void NbaPlayerSwapPeek();                 // Share is held: show the faces for a moment
void NbaPlayerSwapSettings(bool save);    // load / save the setting
