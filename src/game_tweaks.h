// NBA JAM: On Fire Edition - the F10 panel's GAME page: live match settings (turbo per player,
// the ball, the hoops, rubber banding, game rules). See src/game_tweaks.cpp.

#pragma once

// Unlimited turbo for match slot id (0-3, the HUD's order): the meter is kept full.
void NbaTurboSetUnlimited(int id, bool on);
bool NbaTurboUnlimited(int id);
// From the store's setter (game thread): slot id's meter was published as value (0-100).
void NbaTurboPublished(int id, int value);
// Research (NBAJAM_TURBO_FIND): called with each new meter value, on the game thread.
void NbaTurboFindStep(int slot, int value);

// The GAME page.
void NbaGameUi();
// Load / save (from NbaSettingsTick); also starts the worker.
void NbaGameSettings(bool save);

// From the rig set-up hook (src/anim_probe.cpp NbaRigDefault), every default it stores: raises the
// hoops' arm by the rim height setting (read from live_tweaks.ini as the game starts).
#include <cstdint>
void NbaHoopRigStore(uint32_t self, uint32_t index, const char* name);
float NbaHoopHeightFt();
// The FUN page's animation: the ball drawn at size k (0 = back to the GAME page's ball size).
void NbaBallAnimate(float k);
