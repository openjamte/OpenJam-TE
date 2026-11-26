// NBA JAM: On Fire Edition - answer the autosave notice by itself
//
// See autosave_notice.cpp.

#pragma once

#include <cstdint>

#include <rex/ppc/context.h>

// Mid-ASM hook on entry to the guest's string constructor (sub_824CED18,
// r5 = the C string it is built from).
void NbaAutosaveNoticeString(PPCRegister& r5);

// Asked once per poll of pad 0 (src/scripted_input.cpp). -1: nothing to do.
// Otherwise the buttons pad 0 should be presented as holding this frame - A
// while the notice is being answered, then 0 for a moment so the game sees it
// let go.
int NbaAutosaveNoticeButtons();
