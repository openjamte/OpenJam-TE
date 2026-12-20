// NBA JAM: On Fire Edition - in-game camera control. See camera.cpp.

#pragma once

#include <rex/ppc/context.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

struct ImGuiIO;

// Mid-asm hook at loc_8280B740 in sub_8280AF58 (a render pass's set-up), just before the
// pass copies its view matrix from renderer+656 (r30) into the pass record (r28+160).
void NbaCameraPass(PPCRegister& r28, PPCRegister& r30);

// Mid-asm hook at loc_82819328, the end of sub_82818F00 (draw the scene): give the game its
// own camera parameters back once the scene has been drawn with ours.
void NbaCameraSceneDone(PPCRegister& r1);

// From the live tweaks overlay: the players on court (name, guest object), every frame.
void NbaCameraPlayers(const std::vector<std::pair<std::string, uint32_t>>& players);
// The players on court as last given (name from the player's record, player object).
std::vector<std::pair<std::string, uint32_t>> NbaCameraPlayerList();

// From the live tweaks overlay: keyboard / mouse every frame, and the panel's controls.
void NbaCameraInput(ImGuiIO& io);

// Camera mode: both sticks fly a free camera (left moves, right looks, triggers down / up)
// and the game is handed a still pad; toggling it off goes back to the view there was.
void NbaCameraModeToggle();

// How many times the dunk cam has switched on (the demo's "dunkcam" waits for it).
uint32_t NbaDunkCamCount();
bool NbaCameraModeOn();
// Put the current view's camera-mode offset back to none.
void NbaCameraResetOffset();
// Back to the game's own camera: out of camera mode, the game's camera, this view's offset
// gone (Share + R3; the CAMERA page's "Game camera"). Other camera settings are kept.
void NbaCameraDefault();
// The demo's fly-through: switch to the free camera and glide it to eye (x, y, z), yaw and
// pitch in degrees, over secs.
void NbaCameraGlide(float x, float y, float z, float yaw_deg, float pitch_deg, float secs);
// A match is being played: the match camera was seen in the last moment (not the menus).
bool NbaCameraInMatch();
// Everything on the CAMERA page back to how it starts (leaving camera mode first).
void NbaCameraResetAll();
void NbaCameraUi();
void NbaVibrationUi();   // the rumble tick box (shown on the GAME page)

// Mid-asm hook at 0x823F1A2C, the end of sub_823F1888 (the game sets its view: View,
// gCameraPos, tViewProjection): ours goes in straight away, so what the game builds later in
// the frame (camera-facing head cards and sprites) is built for our camera too.
void NbaCameraSetView(PPCRegister& r27);

// Mid-asm hook at the start of sub_82812B40 (r3 = a player): which picture of the head sheet is
// drawn, worked out from our camera when it's ours.
bool NbaHeadCell(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5, PPCRegister& r30);

// From the pad hook: turn a left stick (x right, y up, -1..1) so it is relative to our camera
// rather than the game's. False (unchanged) when the game's camera is in use.
bool NbaCameraStick(float* x, float* y);

// For the body sliders: who stands at court position (x, z) - 0 you (P1), 1 your teammate (the
// HUD's two human slots), -1 someone else or not known.
int NbaCameraRole(float x, float z);

// The HUD slot (0 = first name bar, 1 = second) of the player P1 controls, -1 not known.
int NbaCameraYourHudSlot();

namespace rex::input { struct X_INPUT_STATE; struct X_INPUT_VIBRATION; }
// The runtime's pad filters (registered at start-up): every pad state the game is given, and
// every vibration it asks for (false = dropped).
void NbaInputFilter(uint32_t user, rex::input::X_INPUT_STATE* state);
bool NbaVibrationFilter(uint32_t user, rex::input::X_INPUT_VIBRATION* vibration);
