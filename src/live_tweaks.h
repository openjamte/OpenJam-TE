// NBA JAM: On Fire Edition - live tweaks overlay (F10)
//
// See live_tweaks.cpp.

#pragma once

#include <cstdint>
#include <string>

#include <rex/ppc/context.h>

namespace rex {
namespace ui {
class ImGuiDrawer;
}  // namespace ui
}  // namespace rex

// Mid-ASM hook at the end of the routine that sets a player's head scale when
// the player is built (guest 0x82817b78, r31 = the player object).
void NbaLivePlayerBuilt(PPCRegister& r31);

// Start drawing. Safe to call once the ImGui drawer exists.
void NbaLiveTweaksCreate(rex::ui::ImGuiDrawer* drawer);

// While the F10 panel is open it has the controller: the game is handed an untouched pad.
bool NbaOverlayWantsPad();
// Open the panel on a page (0 camera ... 5 fun), or close it (-1), on its next frame (the demo);
// scroll 0-1 shows that far down the page (-1 leaves it).
void NbaOverlayShow(int page, float scroll = -1.0f);
// Reset everything in the panel (as its button does), on its next frame.
void NbaOverlayResetAll();
// A player object on court by record name ("jason_kidd"), from the panel's list; 0 if none.
uint32_t NbaLivePlayerObject(const std::string& name);
