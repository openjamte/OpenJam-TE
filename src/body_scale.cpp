// NBA JAM: On Fire Edition - body-part scaling.
//
// Every joint of the player rig has a scale default (<joint>.s, 1 1 1); no animation touches
// them, and players take a copy of the defaults when they're created. At start-up the rig set-up
// (sub_82307BF0(this, index, name, value)) stores each default at (*(this+64))[index], 16 bytes
// each (x y z w, big-endian floats), and NbaBodyRecord notes which slot is which DOF. The panel
// writes scales there; they show on players created afterwards (the next match).

#include "body_scale.h"
#include "guest_base.h"
#include "host.h"

#include <imgui.h>
#include <rex/logging.h>
#include <windows.h>

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace {

std::mutex g_lock;
// DOF name without its layout prefix ("LeftFoot.s") -> every (object, index) that holds it
std::map<std::string, std::vector<std::pair<uint32_t, uint32_t>>> g_slots;
uint64_t g_last_record = 0;   // when the rig set-up last stored a scale (it takes a few frames)

bool Readable(const void* p, size_t n) {
  MEMORY_BASIC_INFORMATION mbi{};
  if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
  if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
  return reinterpret_cast<const uint8_t*>(p) + n <=
         reinterpret_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
}

uint32_t GetU(const uint8_t* p) {
  uint32_t w;
  std::memcpy(&w, p, 4);
  return __builtin_bswap32(w);
}

void PutF(uint8_t* p, float f) {
  uint32_t w;
  std::memcpy(&w, &f, 4);
  w = __builtin_bswap32(w);
  std::memcpy(p, &w, 4);
}

float GetF(const uint8_t* p) {
  uint32_t w = GetU(p);
  float f;
  std::memcpy(&f, &w, 4);
  return f;
}

struct Part {
  const char* label;
  std::vector<const char*> dofs;
  float value = 1.0f;
};

std::vector<Part>& Parts() {
  static std::vector<Part> parts = {
      {"Feet (big shoes)", {"LeftFoot.s", "RightFoot.s"}},
      {"Hands", {"LeftHand.s", "RightHand.s"}},
      {"Forearms", {"LeftForeArm_Scale.s", "RightForeArm_Scale.s"}},
      {"Upper arms", {"LeftArm_Scale.s", "RightArm_Scale.s"}},
      {"Shins", {"LeftLeg.s", "RightLeg.s"}},
      {"Thighs", {"LeftUpLeg.s", "RightUpLeg.s"}},
      {"Neck", {"Neck.s"}},
      {"Chest", {"Spine3.s"}},
      {"Whole player", {"Hips.s"}},
  };
  return parts;
}

// Write one scale into every slot that holds the DOF.
int Apply(const char* dof, float value) {   // with g_lock held
  const auto it = g_slots.find(dof);
  if (it == g_slots.end()) return 0;
  uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
  int n = 0;
  for (const auto& [self, index] : it->second) {
    if (!Readable(base + self + 64, 4)) continue;
    const uint32_t values = GetU(base + self + 64);
    uint8_t* p = base + values + 16 * index;
    if (values < 0x40000000u || !Readable(p, 16)) continue;
    PutF(p, value);
    PutF(p + 4, value);
    PutF(p + 8, value);
    ++n;
  }
  return n;
}

}  // namespace

void NbaBodyRecord(uint32_t self, uint32_t index, const char* name) {
  // "StaticRig.LeftFoot.s" -> "LeftFoot.s"
  const char* dot = std::strchr(name, '.');
  const std::string key = dot ? dot + 1 : name;
  if (key.size() < 2 || key.compare(key.size() - 2, 2, ".s") != 0) return;
  std::lock_guard<std::mutex> g(g_lock);
  auto& v = g_slots[key];
  for (const auto& s : v)
    if (s.first == self && s.second == index) return;
  v.emplace_back(self, index);
  g_last_record = NbaNowMs();
}

void NbaBodyTick() {
  // NBAJAM_BODY="Feet=2,Hands=1.5" (labels up to the first space or bracket, any case):
  // applied once, a little after the rig set-up has stored its defaults.
  static const std::string text = NbaEnv("NBAJAM_BODY");
  static bool done = false;
  if (done || text.empty()) return;
  std::lock_guard<std::mutex> g(g_lock);
  if (g_slots.empty() || NbaNowMs() - g_last_record < 2000) return;   // wait for the set-up to finish
  done = true;
  {
    uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
    std::string keys;
    int shown = 0;
    for (const auto& [k, v] : g_slots) {
      if (shown++ < 6) keys += " " + k;
    }
    const auto it = g_slots.find("LeftFoot.s");
    REXLOG_INFO("body scale: {} scale DOFs recorded (e.g.{}); LeftFoot.s {}", g_slots.size(), keys,
                it == g_slots.end() ? std::string("not recorded") : std::to_string(it->second.size()) + " slot(s)");
    if (it != g_slots.end())
      for (const auto& [self, index] : it->second) {
        const uint32_t values = Readable(base + self + 64, 4) ? GetU(base + self + 64) : 0;
        REXLOG_INFO("body scale:   object 0x{:08X} index {} values array 0x{:08X}", self, index, values);
      }
  }
  size_t at = 0;
  while (at < text.size()) {
    size_t end = text.find(',', at);
    if (end == std::string::npos) end = text.size();
    const std::string item = text.substr(at, end - at);
    at = end + 1;
    const size_t eq = item.find('=');
    if (eq == std::string::npos) continue;
    std::string key = item.substr(0, eq);
    for (char& c : key) c = char(std::tolower(static_cast<unsigned char>(c)));
    const float value = std::strtof(item.c_str() + eq + 1, nullptr);
    for (Part& part : Parts()) {
      std::string label = part.label;
      for (char& c : label) c = char(std::tolower(static_cast<unsigned char>(c)));
      if (label.rfind(key, 0) != 0) continue;
      part.value = value;
      int n = 0;
      for (const char* d : part.dofs) n += Apply(d, value);
      REXLOG_INFO("body scale: {} = {:.2f} ({} slots)", part.label, value, n);
    }
  }
}

void NbaBodyUi() {
  std::lock_guard<std::mutex> g(g_lock);
  if (g_slots.empty()) {
    ImGui::TextDisabled("(the rig hasn't been set up yet)");
    return;
  }
  bool any_changed = false;
  for (Part& part : Parts()) {
    ImGui::PushID(part.label);
    if (ImGui::SliderFloat(part.label, &part.value, 0.3f, 3.0f, "%.2fx")) {
      for (const char* d : part.dofs) Apply(d, part.value);
      any_changed = true;
    }
    ImGui::PopID();
  }
  if (ImGui::Button("Reset body parts")) {
    for (Part& part : Parts()) {
      part.value = 1.0f;
      for (const char* d : part.dofs) Apply(d, 1.0f);
    }
  }
  ImGui::TextDisabled("Shows on players created after the change (the next match).");
  (void)any_changed;
}
