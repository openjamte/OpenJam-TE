// NBA JAM: On Fire Edition - the match's keyed store of per-player values. See stat_store.cpp.

#pragma once

#include <rex/ppc/context.h>

// The ten ratings (editor order: speed, 3pt, 2pt, dunk, pass, dribble, steal, block, strength,
// clutch) as the match keeps them, rating / 10, for match slot id. False until the match has
// filled them.
bool NbaStatRatings(int id, float out[10]);
bool NbaStatSetRatings(int id, const float in[10]);
// The height scale (ScaledHeight) the match keeps for slot id.
bool NbaStatHeight(int id, float* out);
bool NbaStatSetHeight(int id, float scale);
// The match slot whose ratings are these (within a little), or -1.
int NbaStatFindPlayer(const float want[10]);

// The hook (sub_82712CB0's entry).
void NbaStatSet(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5);
