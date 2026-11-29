// NBA JAM: On Fire Edition - which code reads a stretch of guest memory (research). See mem_watch.cpp.

#pragma once

#include <cstdint>
#include <string>

void NbaMemWatchStart();   // once; acts only with NBAJAM_MEM_WATCH set
// From the player-built hook: NBAJAM_MEM_WATCH="built:name|..." arms there.
void NbaMemWatchBuilt(uint32_t obj, const std::string& name);
