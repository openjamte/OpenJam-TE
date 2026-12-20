// NBA JAM: On Fire Edition - the F10 panel's settings, kept between runs.
//
// A plain key=value file beside the executable (live_tweaks.ini). Each part of the panel
// reads its values once at start and hands them back every couple of seconds; the file is
// written only when something changed. See src/settings.cpp.

#pragma once

#include <map>
#include <string>
#include <utility>
#include <vector>

// Called from the panel's draw, every frame: loads once, then saves what changed.
void NbaSettingsTick();

// For the parts' own load / save functions (save = true: put the value in; false: read it out
// if the file had it, leaving the variable alone if not).
void NbaSettingF(bool save, const std::string& key, float& v);
void NbaSettingI(bool save, const std::string& key, int& v);
void NbaSettingB(bool save, const std::string& key, bool& v);
void NbaSettingS(bool save, const std::string& key, std::string& v);   // "" = not set

// From any thread (the game's own Settings screen): set keys to values ("" removes the key, so
// the part uses its own default), applied on the panel's next frame as if the file had said so.
void NbaSettingsRequest(const std::vector<std::pair<std::string, std::string>>& values);
// From any thread: every key's value as last saved, with requests not yet applied on top.
std::map<std::string, std::string> NbaSettingsSnapshot();

// While held (the demo), nothing is written to the file; requests still go in.
void NbaSettingsHold(bool hold);

// Forget every key starting with prefix (before saving a group whose members come and go).
void NbaSettingsErase(const std::string& prefix);

// The parts' load / save, run by NbaSettingsTick.
void NbaCameraSettings(bool save);   // src/camera.cpp
void NbaBodySettings(bool save);     // src/body_scale.cpp
void NbaOverlaySettings(bool save);  // src/live_tweaks.cpp
