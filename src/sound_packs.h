// NBA JAM: On Fire Edition - choosing between versions of the game's sound (the announcer now,
// more later), live. See sound_packs.cpp.

#pragma once

#include <imgui.h>

void NbaSoundStart();               // the background worker (finds the banks, applies choices)
void NbaSoundUi();                  // the panel's SOUND section
void NbaSoundSettings(bool save);   // live_tweaks.ini (src/settings.cpp)
void NbaSoundSet(int pack, int version);   // tests: pack 0 = announcer
