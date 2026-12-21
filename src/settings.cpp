// NBA JAM: On Fire Edition - the F10 panel's settings, kept between runs. See settings.h.

#include "settings.h"

#include <atomic>
#include "effects.h"
#include "player_swap.h"
#include "game_tweaks.h"
#include "live_render.h"

#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>

#include <rex/logging.h>

#include "host.h"
#include "sound_packs.h"

namespace {

std::map<std::string, std::string> g_values;   // panel thread only

// The game's Settings screen asks from its own thread: requests wait here for the panel's frame,
// and it reads a copy of the values.
std::mutex g_shared_lock;
std::vector<std::pair<std::string, std::string>> g_requests;
std::map<std::string, std::string> g_snapshot;

void Publish() {
  std::lock_guard<std::mutex> g(g_shared_lock);
  g_snapshot = g_values;
}

std::filesystem::path File() {
  wchar_t exe[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  return std::filesystem::path(exe).parent_path() / "live_tweaks.ini";
}

std::string Serialise() {
  std::string out = "# OpenJam TE F10 panel settings - written by the game; delete to start afresh\n";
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
  NbaLiveRenderSettings(save);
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

void NbaSettingS(bool save, const std::string& key, std::string& v) {
  if (save) {
    if (v.empty()) g_values.erase(key);
    else g_values[key] = v;
  } else if (auto it = g_values.find(key); it != g_values.end()) {
    v = it->second;
  }
}

void NbaSettingB(bool save, const std::string& key, bool& v) {
  int i = v ? 1 : 0;
  NbaSettingI(save, key, i);
  v = i != 0;
}

void NbaSettingsRequest(const std::vector<std::pair<std::string, std::string>>& values) {
  std::lock_guard<std::mutex> g(g_shared_lock);
  g_requests.insert(g_requests.end(), values.begin(), values.end());
}

std::map<std::string, std::string> NbaSettingsSnapshot() {
  std::lock_guard<std::mutex> g(g_shared_lock);
  std::map<std::string, std::string> out = g_snapshot;
  for (const auto& [k, v] : g_requests) {
    if (v.empty()) out.erase(k); else out[k] = v;
  }
  return out;
}

std::atomic<bool> g_hold{false};
void NbaSettingsHold(bool hold) { g_hold = hold; }

void NbaSettingsTick() {
  static bool loaded = false;
  static std::string written;
  static uint64_t last = 0;
  if (loaded) {   // the game's Settings screen asked for something: in, through every part
    std::vector<std::pair<std::string, std::string>> asked;
    {
      std::lock_guard<std::mutex> g(g_shared_lock);
      asked.swap(g_requests);
    }
    if (!asked.empty()) {
      RunAll(true);
      for (const auto& [k, v] : asked) {
        if (v.empty()) g_values.erase(k); else g_values[k] = v;
      }
      Publish();   // parts that read NbaSettingsSnapshot() (the characters) see the new values
      RunAll(false);
      RunAll(true);
      Publish();
      if (last != ~0ull) last = 0;   // saved on this frame
    }
  }
  if (!loaded) {
    loaded = true;
    if (NbaEnvOn("NBAJAM_NO_SETTINGS")) {   // tests: start from the defaults, write nothing
      written = "-";
      last = ~0ull;
      RunAll(true);   // the defaults, for the game's Settings screen to show
      Publish();
      return;
    }
    Load();
    Publish();   // the snapshot holds what was loaded before the parts read it
    RunAll(false);
    NbaSoundStart();   // applies the saved sound choices once the game has its banks loaded
    RunAll(true);
    written = Serialise();   // what's there now counts as saved
    last = NbaNowMs();
    Publish();
    return;
  }
  if (last == ~0ull || g_hold) return;
  const uint64_t now = NbaNowMs();
  if (now - last < 2000) return;
  last = now;
  RunAll(true);
  Publish();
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
