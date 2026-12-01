// NBA JAM: On Fire Edition - the match's keyed store of per-player values. See stat_store.cpp.

#pragma once

#include <cstdint>
#include <string>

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

// Any of the store's per-player keys by name ("PLAYER_SPEECH_ID"): its entry (0 if not found),
// and a slot's raw 32-bit value (text values are kept as FNV-1 hashes).
uint32_t NbaStatEntry(const char* key);
bool NbaStatGetInt(const char* key, int id, uint32_t* out);
// The match's rules, in the same store: an entry by name and its (one) value's address, 0 if not
// found; and an integer rule's value.
uint32_t NbaStatRuleEntry(const char* key);
bool NbaStatRuleInt(const char* key, int32_t* out);
bool NbaStatSetInt(const char* key, int id, uint32_t v);

// A text value (a package name): set through the game's own setter on a game thread, from
// NbaStatPump (the pad hook), so the entry's table knows the text.
void NbaStatSetText(const char* key, int id, const std::string& text);
void NbaStatPump(PPCRegister& r3);
// A text value only when another player in the match already has it (so it's loaded); written
// as its hash, no game call. False (and nothing written) otherwise.
bool NbaStatSetTextIfLoaded(const char* key, int id, const std::string& text);

// The hook (sub_82712CB0's entry).
void NbaStatSet(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5, PPCRegister& r1);
