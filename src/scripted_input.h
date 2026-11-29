// NBA JAM: On Fire Edition - scripted controller input
//
// See scripted_input.cpp. Codegen emits its own extern declaration for each
// hook, so nothing needs to include this; it exists for the implementation
// file and for readers.

#pragma once

#include <rex/ppc/context.h>

// 0x8299C6D4, the instruction after the XamInputGetState call in
// sub_8299C658. r1 is the stack pointer the XINPUT_STATE sits on (at +208,
// buttons at +212); r26 still holds the user index the call was made with.
void NbaScriptedInput(PPCRegister& r1, PPCRegister& r26, PPCRegister& r3);

// The left stick of the pad the game listens to, -1..1 each way (up positive).
void NbaPadLeftStick(float* x, float* y);

// The real pad's right stick (x right, y up, -1..1), for looking around with our camera.
void NbaPadRightStick(float* x, float* y);

// From the runtime's pad filter: the right stick a real pad (user 0-3) is sending.
void NbaPadSetRightStick(uint32_t user, int x, int y);

// The real pads' buttons and left trigger as last read (all pads together), for the overlay.
void NbaPadRecordRaw(uint32_t user, uint16_t buttons, uint8_t left_trigger);
void NbaPadRaw(uint16_t* buttons, uint8_t* left_trigger);
