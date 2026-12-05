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
