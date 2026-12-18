// NBA JAM: On Fire Edition - the game's particle effects (flaming ball, fire trails, ...), set off
// from the F10 panel. See src/effects.cpp.

#pragma once

#include <string>

#include <rex/ppc/context.h>

// Hook at sub_822819F0's entry: an effect event is triggered on an entity's effect object.
void NbaFxTrigger(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5, PPCRegister& r6, PPCRegister& r7);
// From the pad hook (a game thread): fire whatever the panel asked for.
void NbaFxPump(PPCRegister& r3);
// The particle XML reader sub_82287B48, at each element: adds the extra effects to the match.
void NbaFxParse(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5, PPCRegister& r6, PPCRegister& r7);
// The EFFECTS page, and its settings (from NbaSettingsTick).
void NbaFxUi();
void NbaFxSettings(bool save);
// Fire an effect event by name (the game's, e.g. GLASS_BREAK, or the panel's own); from any thread.
void NbaFxShoot(const std::string& event, int index);
// Is the player in HUD slot stat_id (0-3) on fire, as the effect events last said: 0 no, 1 fire
// (PLAYER_FIRE / FIRETRAIL on), 2 team fire (TEAMFIRETRAIL on, blue). Any thread.
int NbaFxFireOf(int stat_id);
