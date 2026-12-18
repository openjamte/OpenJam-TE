// NBA JAM: On Fire Edition - swapping a player for another during play. See player_swap.cpp.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace rex::ui { class ImmediateDrawer; }

void NbaPlayerSwapStart();                // the background worker (index, archives, surveys)
void NbaPlayerSwapAsk(int slot, int step);   // slot on court; step +1 / -1 through the team, 0 = back
void NbaPlayerSwapUi();                   // the panel's SWAP PLAYERS section
// pad: +1 / -1 the next / previous player for the marked one, or mark another player on court
constexpr int kSwapMarkNext = 10, kSwapMarkPrevious = 11;
void NbaPlayerSwapPad(int what);
void NbaPlayerSwapNote();                 // a moment's note on screen after a pad swap
void NbaPlayerSwapSetDrawer(rex::ui::ImmediateDrawer* drawer);   // for the faces' pictures
void NbaPlayerSwapFaces();                // the faces under the HUD's name bars (every frame)
void NbaPlayerSwapFacesUi();              // the panel's setting for them
void NbaPlayerSwapPeek();                 // Share is held: show the faces for a moment
void NbaPlayerSwapSettings(bool save);    // load / save the setting
void NbaPlayerStatsUi();                 // the PLAYER page's STATS: live ratings and height
// The name of the player in match slot stat_id (the HUD's order), "" if not known.
std::string NbaPlayerSwapNameOf(int stat_id);

// For the live renderer: what a player on court wears now (after a swap, the one shown), found by
// his ATTRIBDB key or name as the player object's record has it. false: not one of this match's
// players, or not known yet (the index not loaded, or busy - ask again later).
struct NbaPlayerKit {
  std::string face, body, shoes, jersey;   // texture names in ge_player_big.ast
  std::string build;                       // body geometry: AVERAGE_BODY_GEO, THIN_.., RIPPED_..
};
bool NbaPlayerSwapKitOf(const std::string& who, NbaPlayerKit* out);
// The HUD slot (stat id) of the player found the same way; -1 not known, -2 busy (ask again).
int NbaPlayerSwapStatIdOf(const std::string& who);
// Is this player's body texture (as loaded) at this physical address? (Whose a draw is.)
bool NbaPlayerSwapBodyAt(const std::string& who, uint32_t physical);
// A texture of ge_player_big.ast as RGBA (its full-size image); empty if not there, not DXT, or busy.
std::vector<uint8_t> NbaPlayerSwapPicture(const std::string& name, int* w, int* h);
