// NBA JAM: On Fire Edition - demo mode: a timeline that shows off what OpenJam TE adds, with
// captions on screen, for making a video. See demo_mode.cpp.

#pragma once

#include <imgui.h>

// Every frame, from the F10 panel's draw (the panel thread): F8 starts / stops it, runs the
// timeline and draws the captions.
void NbaDemoTick(ImGuiIO& io);
// Start it, or stop it and put everything back.
void NbaDemoToggle();
bool NbaDemoRunning();

// The demo's "continue on": A tapped on pad 0 every few seconds (through the stats screens
// between quarters, while the computer plays everyone); -1 when it isn't on.
int NbaDemoPadButtons();
