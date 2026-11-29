// NBA JAM: On Fire Edition - the F10 panel's settings, kept between runs.
//
// A plain key=value file beside the executable (live_tweaks.ini). Each part of the panel
// reads its values once at start and hands them back every couple of seconds; the file is
// written only when something changed. See src/settings.cpp.

#pragma once

#include <string>

// Called from the panel's draw, every frame: loads once, then saves what changed.
void NbaSettingsTick();

// For the parts' own load / save functions (save = true: put the value in; false: read it out
// if the file had it, leaving the variable alone if not).
void NbaSettingF(bool save, const std::string& key, float& v);
void NbaSettingI(bool save, const std::string& key, int& v);
void NbaSettingB(bool save, const std::string& key, bool& v);

// Forget every key starting with prefix (before saving a group whose members come and go).
void NbaSettingsErase(const std::string& prefix);

// The parts' load / save, run by NbaSettingsTick.
void NbaCameraSettings(bool save);   // src/camera.cpp
void NbaBodySettings(bool save);     // src/body_scale.cpp
void NbaOverlaySettings(bool save);  // src/live_tweaks.cpp
