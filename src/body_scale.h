// NBA JAM: On Fire Edition - body-part scaling. See body_scale.cpp.

#pragma once

#include <cstdint>

// From the rig set-up hook (sub_82307BF0): one default value stored at (this, index) for DOF name.
void NbaBodyRecord(uint32_t self, uint32_t index, const char* name);

// Every overlay frame: applies NBAJAM_BODY once the rig is set up.
void NbaBodyTick();

// The F10 panel's "Body parts" section.
void NbaBodyUi();
// Every body slider back to 1x (and the foot shape to its default), live.
void NbaBodyResetAll();

// From the overlay's animation: multiply everyone's feet and whole-body size (1 = off).
void NbaBodyAnimate(float feet, float body);

// Which way the player standing at court position (x, z) faces (unit x, z), from their pose.
bool NbaBodyFacing(float x, float z, float* fx, float* fz);
