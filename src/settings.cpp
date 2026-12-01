// NBA JAM: On Fire Edition - the F10 panel's settings, kept between runs. See settings.h.

#include "settings.h"
#include "effects.h"
#include "player_swap.h"
#include "game_tweaks.h"

#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>

#include <rex/logging.h>

#include "host.h"
#include "sound_packs.h"

namespace {

std::map<std::string, std::string> g_values;   // panel thread only

std::filesystem::path File() {
  wchar_t exe[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  return std::filesystem::path(exe).parent_path() / "live_tweaks.ini";
}

std::string Serialise() {
  std::string out = "# OpenJam F10 panel settings - written by the game; delete to start afresh\n";
  for (const auto& [k, v] : g_values) out += k + "=" + v + "\n";
  return out;
}

void Load() {
  std::ifstream in(File());
  if (!in) {
    REXLOG_INFO("settings: no {} yet", File().string());
    return;
  }
  std::string line;
  int n = 0;
  while (std::getline(in, line)) {
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    if (line.empty() || line[0] == '#') continue;
    const size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    g_values[line.substr(0, eq)] = line.substr(eq + 1);
    ++n;
  }
  REXLOG_INFO("settings: {} value(s) from {}", n, File().string());
}

void RunAll(bool save) {
  NbaCameraSettings(save);
  NbaBodySettings(save);
  NbaOverlaySettings(save);
  NbaSoundSettings(save);
  NbaPlayerSwapSettings(save);
  NbaGameSettings(save);
  NbaFxSettings(save);
}

}  // namespace

void NbaSettingF(bool save, const std::string& key, float& v) {
  if (save) {
    char b[32];
    std::snprintf(b, sizeof(b), "%.4f", v);
    g_values[key] = b;
  } else if (auto it = g_values.find(key); it != g_values.end()) {
    v = std::strtof(it->second.c_str(), nullptr);
  }
}

void NbaSettingsErase(const std::string& prefix) {
  for (auto it = g_values.lower_bound(prefix); it != g_values.end() && it->first.rfind(prefix, 0) == 0;)
    it = g_values.erase(it);
}

void NbaSettingI(bool save, const std::string& key, int& v) {
  if (save) {
    g_values[key] = std::to_string(v);
  } else if (auto it = g_values.find(key); it != g_values.end()) {
    v = std::atoi(it->second.c_str());
  }
}

void NbaSettingB(bool save, const std::string& key, bool& v) {
  int i = v ? 1 : 0;
  NbaSettingI(save, key, i);
  v = i != 0;
}

void NbaSettingsTick() {
  static bool loaded = false;
  static std::string written;
  static uint64_t last = 0;
  if (!loaded) {
    loaded = true;
    if (NbaEnvOn("NBAJAM_NO_SETTINGS")) {   // tests: start from the defaults, write nothing
      written = "-";
      last = ~0ull;
      return;
    }
    Load();
    RunAll(false);
    NbaSoundStart();   // applies the saved sound choices once the game has its banks loaded
    RunAll(true);
    written = Serialise();   // what's there now counts as saved
    last = NbaNowMs();
    return;
  }
  if (last == ~0ull) return;
  const uint64_t now = NbaNowMs();
  if (now - last < 2000) return;
  last = now;
  RunAll(true);
  const std::string text = Serialise();
  if (text == written) return;
  const std::filesystem::path tmp = File().string() + ".tmp";
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) return;
    out << text;
  }
  std::error_code ec;
  std::filesystem::rename(tmp, File(), ec);
  if (ec) {
    REXLOG_WARN("settings: couldn't write {}: {}", File().string(), ec.message());
    return;
  }
  written = text;
  REXLOG_INFO("settings: saved");
}
