// NBA JAM: On Fire Edition - body-part scaling.
//
// Every joint of the player rig has a scale default (<joint>.s, 1 1 1); no animation touches
// them, and players take a copy of the defaults when they're created. At start-up the rig set-up
// (sub_82307BF0(this, index, name, value)) stores each default at (*(this+64))[index], 16 bytes
// each (x y z w, big-endian floats), and NbaBodyRecord notes which slot is which DOF. The panel
// writes scales there - for players the game creates later - and into every player's live pose.
//
// The live pose: each player has a block of joint values in rig order, rotation then position
// then scale (16 bytes each), that the animation overwrites only where it animates; the scales
// stay as they were copied, so writing them there shows at once. The game creates the players
// once and reuses them for every match, so the defaults alone only reach the first match. The
// blocks are found by the two ankle positions (LeftFoot.t, and RightFoot.t 288 bytes on), whose
// y and z the panel never changes; the other joints' offsets from the ankle were mapped in a match.

#include "body_scale.h"
#include "guest_base.h"
#include "host.h"

#include <imgui.h>
#include <rex/logging.h>
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <chrono>
#include <string>
#include <thread>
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

// Big feet: a foot k times bigger is scaled less along its length than across, so it reads as a
// chunky shoe rather than a long clown shoe. The foot joint's local x runs down the shoe to the
// toe (the toe sits at +0.87 x), z across it, y mostly down through the heel (the bone is tilted
// 34 degrees). g_foot_shape weighs each axis; NBAJAM_FOOT_SHAPE="wx,wy,wz" overrides it.
// The shins grow along with the feet (kShinFollow of the extra), so the leg widens into the shoe.
float g_foot_shape[3] = {0.5f, 1.0f, 1.0f};
constexpr float kShinFollow = 0.33f;
float g_feet = 1.0f;   // the Feet slider, for the shins (g_lock)
void FootAxes(float k, float out[3]) {
  for (int i = 0; i < 3; ++i) out[i] = 1.0f + (k - 1.0f) * g_foot_shape[i];
}

struct Part {
  const char* label;
  std::vector<const char*> dofs;
  float value = 1.0f;
};

// Where each scale sits in a live pose, in bytes from LeftFoot.t (the joint's position + 16).
const std::map<std::string, int>& PoseOffsets() {
  static const std::map<std::string, int> m = {
      {"Hips.s", -144 + 16},     {"LeftUpLeg.s", -96 + 16},  {"LeftLeg.s", -48 + 16},
      {"LeftFoot.s", 0 + 16},    {"RightUpLeg.s", 192 + 16}, {"RightLeg.s", 240 + 16},
      {"RightFoot.s", 288 + 16}, {"Spine3.s", 624 + 16},     {"Neck.s", 720 + 16},
      {"LeftHand.s", 1008 + 16}, {"LeftForeArm_Scale.s", 2112 + 16}, {"LeftArm_Scale.s", 2208 + 16},
      {"RightHand.s", 2400 + 16}, {"RightForeArm_Scale.s", 3504 + 16}, {"RightArm_Scale.s", 3600 + 16},
  };
  return m;
}
constexpr int kRightAnkle = 288;

std::vector<uint32_t> g_poses;      // guest address of LeftFoot.t in each live pose (g_lock)
uint8_t g_sig[2][8];                // y z of LeftFoot.t / RightFoot.t as the game set them
bool g_have_sig = false;
float g_ankle_rest[2] = {0, 0};     // x of the same, before any lift

std::vector<Part>& Parts() {
  static std::vector<Part> parts = {
      {"Big feet", {"LeftFoot.s", "RightFoot.s"}},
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

bool IsFoot(const char* dof) { return std::strcmp(dof, "LeftFoot.s") == 0 || std::strcmp(dof, "RightFoot.s") == 0; }
bool IsShin(const char* dof) { return std::strcmp(dof, "LeftLeg.s") == 0 || std::strcmp(dof, "RightLeg.s") == 0; }

void PutScale(uint8_t* p, const char* dof, float value) {
  if (IsShin(dof)) value *= 1.0f + (g_feet - 1.0f) * kShinFollow;
  float v[3] = {value, value, value};
  if (IsFoot(dof)) FootAxes(value, v);
  PutF(p, v[0]);
  PutF(p + 4, v[1]);
  PutF(p + 8, v[2]);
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
    PutScale(p, dof, value);
    ++n;
  }
  return n;
}

// Feet scale around the ankle, which stands 0.65 above the floor in the rest pose: a foot k
// times bigger puts its sole (k - 1) * 0.65 under the court. The ankle's offset down the shin
// (<foot>.t, x; no animation touches it) is shortened by that much so big shoes stand on the
// floor (approximate when the foot is tilted, e.g. on tiptoe).
constexpr float kAnkleHeight = 0.65f;
// The floor straight below the ankle is (0.56, 0.83) along the foot's local (x, y), so scaling
// those by (ax, ay) puts it (0.31 ax + 0.69 ay) ankle-heights down.
float Lift(float feet) {
  if (feet <= 1.0f) return 0.0f;
  float a[3];
  FootAxes(feet, a);
  return kAnkleHeight * (0.31f * (a[0] - 1.0f) + 0.69f * (a[1] - 1.0f));
}
void TakeSignature(uint8_t* base);
int LiftAnkles(float feet);
// The feet also move the shins (see kShinFollow) and the ankles.
void FeetChanged(float feet) {   // with g_lock held
  g_feet = feet;
  for (const Part& part : Parts())
    for (const char* d : part.dofs)
      if (IsShin(d)) Apply(d, part.value);
  LiftAnkles(feet);
}

int LiftAnkles(float feet) {   // with g_lock held
  static std::map<std::pair<uint32_t, uint32_t>, float> rest;   // the shin offsets as the game set them
  uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
  TakeSignature(base);   // before the first lift changes them
  int n = 0;
  for (const char* dof : {"LeftFoot.t", "RightFoot.t"}) {
    const auto it = g_slots.find(dof);
    if (it == g_slots.end()) continue;
    for (const auto& slot : it->second) {
      const uint32_t values = Readable(base + slot.first + 64, 4) ? GetU(base + slot.first + 64) : 0;
      uint8_t* p = base + values + 16 * slot.second;
      if (values < 0x40000000u || !Readable(p, 16)) continue;
      auto r = rest.find(slot);
      if (r == rest.end()) r = rest.emplace(slot, GetF(p)).first;
      PutF(p, std::max(r->second * 0.4f, r->second - Lift(feet)));
      ++n;
    }
  }
  return n;
}

bool PoseOk(const uint8_t* base, uint32_t a) {   // a = LeftFoot.t in a pose
  const uint8_t* p = base + a;
  if (!Readable(p - 160, 160 + 3600 + 48)) return false;
  if (std::memcmp(p + 4, g_sig[0], 8) != 0 || std::memcmp(p + kRightAnkle + 4, g_sig[1], 8) != 0) return false;
  float q = 0;   // the slot before is the foot's rotation: a unit quaternion
  for (int i = 0; i < 4; ++i) q += GetF(p - 16 + 4 * i) * GetF(p - 16 + 4 * i);
  return q > 0.98f && q < 1.02f;
}

// The ankles as the game set them (from the rig defaults), once.
void TakeSignature(uint8_t* base) {   // with g_lock held
  if (g_have_sig) return;
  const char* names[2] = {"LeftFoot.t", "RightFoot.t"};
  uint8_t sig[2][8];
  float rest[2];
  for (int k = 0; k < 2; ++k) {
    const auto it = g_slots.find(names[k]);
    if (it == g_slots.end() || it->second.empty()) return;
    const auto [self, index] = it->second.front();
    if (!Readable(base + self + 64, 4)) return;
    const uint32_t values = GetU(base + self + 64);
    if (values < 0x40000000u || !Readable(base + values + 16 * index, 16)) return;
    std::memcpy(sig[k], base + values + 16 * index + 4, 8);
    rest[k] = GetF(base + values + 16 * index);
  }
  std::memcpy(g_sig, sig, sizeof(sig));
  g_ankle_rest[0] = rest[0];   // taken before LiftAnkles first changes them (it calls this)
  g_ankle_rest[1] = rest[1];
  g_have_sig = true;
}

// Every live pose in guest memory (the main mapping only, not its mirrors). Not under g_lock.
std::vector<uint32_t> ScanPoses(uint8_t* base, const uint8_t* sig0, const uint8_t* sig1) {
  std::vector<uint32_t> found;
  uint64_t a = 0x40000000ull;
  while (a < 0xC0000000ull) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(base + a, &mbi, sizeof(mbi))) break;
    const uint64_t start = uint64_t(reinterpret_cast<uint8_t*>(mbi.BaseAddress) - base);
    const uint64_t end = std::min<uint64_t>(start + mbi.RegionSize, 0xC0000000ull);
    if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
      for (uint64_t x = (std::max(start, a) + 15) & ~15ull; x + kRightAnkle + 16 <= end; x += 16) {
        const uint8_t* p = base + x;
        if (std::memcmp(p + 4, sig0, 8) == 0 && std::memcmp(p + kRightAnkle + 4, sig1, 8) == 0)
          found.push_back(uint32_t(x));
      }
    }
    if (end <= a) break;
    a = end;
  }
  return found;
}

float Lifted(float rest, float feet) { return std::max(rest * 0.4f, rest - Lift(feet)); }

// The panel's values into the live poses.
int ApplyLive(uint8_t* base) {   // with g_lock held
  int n = 0;
  for (const uint32_t a : g_poses) {
    if (!PoseOk(base, a)) continue;
    for (const Part& part : Parts())
      for (const char* d : part.dofs) {
        const auto it = PoseOffsets().find(d);
        if (it == PoseOffsets().end()) continue;
        PutScale(base + a + it->second, d, part.value);
      }
    const float feet = g_feet = Parts()[0].value;
    PutF(base + a, Lifted(g_ankle_rest[0], feet));
    PutF(base + a + kRightAnkle, Lifted(g_ankle_rest[1], feet));
    ++n;
  }
  return n;
}

bool AnyChanged() {   // with g_lock held
  for (const Part& part : Parts())
    if (part.value != 1.0f) return true;
  return false;
}

// Every 2 s while any part isn't 1x (and once after a reset): find the live poses - players come
// and go with the menus - and keep them at the panel's values.
void LiveThread() {
  uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
  bool was_changed = false;
  for (;;) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2000));
    uint8_t sig0[8], sig1[8];
    {
      std::lock_guard<std::mutex> g(g_lock);
      TakeSignature(base);
      const bool changed = AnyChanged();
      const bool go = g_have_sig && (changed || was_changed);
      was_changed = changed;
      if (!go) continue;
      std::memcpy(sig0, g_sig[0], 8);
      std::memcpy(sig1, g_sig[1], 8);
    }
    const std::vector<uint32_t> found = ScanPoses(base, sig0, sig1);
    std::lock_guard<std::mutex> g(g_lock);
    std::vector<uint32_t> ok;
    for (const uint32_t a : found)
      if (PoseOk(base, a)) ok.push_back(a);
    if (ok != g_poses) REXLOG_INFO("body scale: {} live pose(s)", ok.size());
    g_poses = ok;
    ApplyLive(base);
  }
}

void StartLive() {
  static std::once_flag once;
  std::call_once(once, [] { std::thread(LiveThread).detach(); });
}

}  // namespace

void NbaBodyRecord(uint32_t self, uint32_t index, const char* name) {
  // "StaticRig.LeftFoot.s" -> "LeftFoot.s"
  const char* dot = std::strchr(name, '.');
  const std::string key = dot ? dot + 1 : name;
  const bool scale = key.size() > 2 && key.compare(key.size() - 2, 2, ".s") == 0;
  const bool ankle = key == "LeftFoot.t" || key == "RightFoot.t";   // see LiftAnkles
  if (!scale && !ankle) return;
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
  {
    std::lock_guard<std::mutex> g(g_lock);
    if (!g_slots.empty() && NbaNowMs() - g_last_record > 2000) StartLive();
  }
  static const bool shape = [] {
    const std::string t = NbaEnv("NBAJAM_FOOT_SHAPE");
    if (!t.empty()) std::sscanf(t.c_str(), "%f,%f,%f", &g_foot_shape[0], &g_foot_shape[1], &g_foot_shape[2]);
    return true;
  }();
  (void)shape;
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
      if (&part == &Parts()[0]) FeetChanged(value);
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
      if (&part == &Parts()[0]) FeetChanged(part.value);
      any_changed = true;
    }
    ImGui::PopID();
  }
  if (ImGui::Button("Reset body parts")) {
    for (Part& part : Parts()) {
      part.value = 1.0f;
      for (const char* d : part.dofs) Apply(d, 1.0f);
    }
    FeetChanged(1.0f);
    any_changed = true;
  }
  if (any_changed) ApplyLive(reinterpret_cast<uint8_t*>(NbaGuestBase()));
  if (g_poses.empty())
    ImGui::TextDisabled("Shows once players are on court (looked for every 2 s while a part isn't 1x).");
  else
    ImGui::TextDisabled("Live on %d player pose(s).", int(g_poses.size()));
}
