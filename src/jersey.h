// NBA JAM: On Fire Edition - a player's jersey number and back name, changed during a match.
// See jersey.cpp.

#pragma once

#include <string>

#include <rex/ppc/context.h>

// slot: the match slot (as the stat store's); number < 0 or name empty: left as it is
void NbaJerseySet(int slot, int number, const std::string& name);
bool NbaJerseyKnown(int slot);   // the match's jersey for that slot has been seen being drawn
// the match slot of the player on that team (roster team id) with that number, as the match
// was set up; -1 if none or more than one
int NbaJerseySlotOf(int team, int number);
// likewise by the back name (a last name, any case) and number, or the name alone if only one
// slot has it
int NbaJerseySlotByName(const std::string& last, int number);
// the team (roster team id) the player in that slot plays for in this match, or -1
int NbaJerseyTeamOf(int slot);
// The roster row (player ID) the match put in that slot, or -1.
int NbaJerseyRowOf(int slot);
// 1 if the player in that slot is on the home side (wearing the home kit), 0 away, -1 unknown
int NbaJerseyHomeOf(int slot);

// hooks
void NbaJerseySeen(PPCRegister& r3, PPCRegister& r29, PPCRegister& r30, PPCRegister& r31);
void NbaJerseyPump(PPCRegister& r3);   // from the pad hook (game thread)
