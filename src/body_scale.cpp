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
#include "settings.h"
#include "camera.h"
#include "guest_base.h"
#include "host.h"

#include <imgui.h>
#include <rex/logging.h>
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <array>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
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
  std::vector<std::string> joints;   // rig joints it scales (each one's ".s")
  float value = 1.0f;
};

constexpr int kRightAnkle = 288;

// The player rig's joints in order (player_rig in bounce.cba); a live pose holds one 48-byte
// entry per joint in this order - rotation, translation, scale, 16 bytes each - with
// LeftFoot (joint 5) at the address a pose is known by.
constexpr const char* kRigJoints[] = {
    "Reference",  // 0, parent -1
    "AITrajectory",  // 1, parent 0
    "Hips",  // 2, parent 1
    "LeftUpLeg",  // 3, parent 2
    "LeftLeg",  // 4, parent 3
    "LeftFoot",  // 5, parent 4
    "LeftToeBase",  // 6, parent 5
    "LeftFootEnd",  // 7, parent 6
    "LeftUpLegTwist",  // 8, parent 3
    "RightUpLeg",  // 9, parent 2
    "RightLeg",  // 10, parent 9
    "RightFoot",  // 11, parent 10
    "RightToeBase",  // 12, parent 11
    "RightFootEnd",  // 13, parent 12
    "RightUpLegTwist",  // 14, parent 9
    "Spine",  // 15, parent 2
    "Spine1",  // 16, parent 15
    "Spine2",  // 17, parent 16
    "Spine3",  // 18, parent 17
    "Spine4",  // 19, parent 18
    "Neck",  // 20, parent 19
    "Head",  // 21, parent 20
    "Head_End",  // 22, parent 21
    "LeftShoulder",  // 23, parent 18
    "LeftArm",  // 24, parent 23
    "LeftForeArm",  // 25, parent 24
    "LeftHand",  // 26, parent 25
    "LeftHandThumb1",  // 27, parent 26
    "LeftHandThumb2",  // 28, parent 27
    "LeftHandThumb3",  // 29, parent 28
    "LeftHandThumbEnd",  // 30, parent 29
    "LeftHandIndex1",  // 31, parent 26
    "LeftHandIndex2",  // 32, parent 31
    "LeftHandIndex3",  // 33, parent 32
    "LeftHandIndexEnd",  // 34, parent 33
    "LeftHandMiddle1",  // 35, parent 26
    "LeftHandMiddle2",  // 36, parent 35
    "LeftHandMiddle3",  // 37, parent 36
    "LeftHandMiddleEnd",  // 38, parent 37
    "LeftHandRing1",  // 39, parent 26
    "LeftHandRing2",  // 40, parent 39
    "LeftHandRing3",  // 41, parent 40
    "LeftHandRingEnd",  // 42, parent 41
    "LeftHandPinky1",  // 43, parent 26
    "LeftHandPinky2",  // 44, parent 43
    "LeftHandPinky3",  // 45, parent 44
    "LeftHandPinkyEnd",  // 46, parent 45
    "LeftHandAux",  // 47, parent 26
    "LeftForeArmTwist",  // 48, parent 25
    "LeftForeArm_Scale",  // 49, parent 25
    "LeftArmTwist",  // 50, parent 24
    "LeftArm_Scale",  // 51, parent 24
    "RightShoulder",  // 52, parent 18
    "RightArm",  // 53, parent 52
    "RightForeArm",  // 54, parent 53
    "RightHand",  // 55, parent 54
    "RightHandThumb1",  // 56, parent 55
    "RightHandThumb2",  // 57, parent 56
    "RightHandThumb3",  // 58, parent 57
    "RightHandThumbEnd",  // 59, parent 58
    "RightHandIndex1",  // 60, parent 55
    "RightHandIndex2",  // 61, parent 60
    "RightHandIndex3",  // 62, parent 61
    "RightHandIndexEnd",  // 63, parent 62
    "RightHandMiddle1",  // 64, parent 55
    "RightHandMiddle2",  // 65, parent 64
    "RightHandMiddle3",  // 66, parent 65
    "RightHandMiddleEnd",  // 67, parent 66
    "RightHandRing1",  // 68, parent 55
    "RightHandRing2",  // 69, parent 68
    "RightHandRing3",  // 70, parent 69
    "RightHandRingEnd",  // 71, parent 70
    "RightHandPinky1",  // 72, parent 55
    "RightHandPinky2",  // 73, parent 72
    "RightHandPinky3",  // 74, parent 73
    "RightHandPinkyEnd",  // 75, parent 74
    "RightHandAux",  // 76, parent 55
    "RightForeArmTwist",  // 77, parent 54
    "RightForeArm_Scale",  // 78, parent 54
    "RightArmTwist",  // 79, parent 53
    "RightArm_Scale",  // 80, parent 53
    "RightAnkleEffectorAux",  // 81, parent 1
    "LeftAnkleEffectorAux",  // 82, parent 1
    "Ball_Scale_Translate",  // 83, parent 1
    "Ball_Rotate",  // 84, parent 83
    "Trajectory",  // 85, parent 1
    "TrajectoryEnd",  // 86, parent 85
    "PropAux",  // 87, parent 1
};
constexpr int kRigCount = int(sizeof(kRigJoints) / sizeof(kRigJoints[0]));
int JointIndex(const std::string& name) {
  for (int i = 0; i < kRigCount; ++i)
    if (name == kRigJoints[i]) return i;
  return -1;
}
// kind: 'q' rotation, 't' translation, 's' scale
int PoseOffset(int joint, char kind) { return (joint - 5) * 48 + (kind == 'q' ? -16 : kind == 't' ? 0 : 16); }

std::vector<uint32_t> g_poses;      // guest address of LeftFoot.t in each live pose (g_lock)
uint8_t g_sig[2][8];                // y z of LeftFoot.t / RightFoot.t as the game set them
bool g_have_sig = false;
float g_ankle_rest[2] = {0, 0};     // x of the same, before any lift

// Scaling in this rig is uneven: a hand's scale alone spreads long thin fingers (seen in game),
// so the hand is scaled with all its finger joints; but scaling every joint of the body compounds
// (arms balloon), so the whole player uses the game's own size instead - the Reference joint's
// scale, which the game sets to each player's height scale (ScaledHeight) - multiplied.
std::vector<std::string> HandJoints() {
  std::vector<std::string> out;
  for (const char* side : {"Left", "Right"}) {
    out.push_back(std::string(side) + "Hand");
    for (const char* f : {"Thumb", "Index", "Middle", "Ring", "Pinky"})
      for (int n = 1; n <= 3; ++n) out.push_back(std::string(side) + "Hand" + f + std::to_string(n));
  }
  return out;
}
enum { kFeetPart = 0, kWholePart = 8 };
std::vector<Part>& Parts() {
  static std::vector<Part> parts = {
      {"Big feet", {"LeftFoot", "RightFoot"}},
      {"Hands", HandJoints()},
      {"Forearms", {"LeftForeArm_Scale", "RightForeArm_Scale"}},
      {"Upper arms", {"LeftArm_Scale", "RightArm_Scale"}},
      {"Shins", {"LeftLeg", "RightLeg"}},
      {"Thighs", {"LeftUpLeg", "RightUpLeg"}},
      {"Neck", {"Neck"}},
      {"Chest", {"Spine3"}},
      {"Whole player", {}},   // the Reference joint, multiplied: see ApplyLive
  };
  return parts;
}

// Per player on court, by role (from the HUD: you, your teammate, the other two), on top of the
// sliders above; and what the overlay's animation sets for everyone.
constexpr int kRoles = 4;
const char* kRoleNames[kRoles] = {"You (P1)", "Teammate", "Opponent 1", "Opponent 2"};
float g_role_feet[kRoles] = {1, 1, 1, 1}, g_role_body[kRoles] = {1, 1, 1, 1};
float g_anim_feet = 1.0f, g_anim_body = 1.0f;

bool IsFootJoint(const std::string& j) { return j == "LeftFoot" || j == "RightFoot"; }
bool IsShinJoint(const std::string& j) { return j == "LeftLeg" || j == "RightLeg"; }

float RoleFeet(int role) { return Parts()[kFeetPart].value * (role >= 0 ? g_role_feet[role] : 1.0f) * g_anim_feet; }
float RoleBody(int role) { return Parts()[kWholePart].value * (role >= 0 ? g_role_body[role] : 1.0f) * g_anim_body; }

// Every touched joint's scale (x y z) for one role (-1 = no role: the sliders only).
std::map<std::string, std::array<float, 3>> Combined(int role) {   // with g_lock held
  std::map<std::string, std::array<float, 3>> out;
  const float feet = RoleFeet(role), body = RoleBody(role);
  for (size_t k = 0; k < Parts().size(); ++k) {
    const Part& part = Parts()[k];
    const float v = k == kFeetPart ? feet : k == kWholePart ? body : part.value;
    for (const std::string& j : part.joints) {
      auto it = out.emplace(j, std::array<float, 3>{1, 1, 1}).first;
      float a[3] = {v, v, v};
      if (k == kFeetPart) FootAxes(v, a);
      for (int i = 0; i < 3; ++i) it->second[size_t(i)] *= a[i];
    }
  }
  const float shin = 1.0f + (feet - 1.0f) * kShinFollow;   // the shins follow the feet
  for (const char* j : {"LeftLeg", "RightLeg"}) {
    auto it = out.emplace(j, std::array<float, 3>{1, 1, 1}).first;
    for (float& c : it->second) c *= shin;
  }
  return out;
}

// The rig defaults (used for players built from now on): the sliders only.
int ApplyDefaults() {   // with g_lock held
  uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
  int n = 0;
  for (const auto& [joint, sc] : Combined(-1)) {
    const auto it = g_slots.find(joint + ".s");
    if (it == g_slots.end()) continue;
    for (const auto& [self, index] : it->second) {
      if (!Readable(base + self + 64, 4)) continue;
      const uint32_t values = GetU(base + self + 64);
      uint8_t* q = base + values + 16 * index;
      if (values < 0x40000000u || !Readable(q, 16)) continue;
      PutF(q, sc[0]); PutF(q + 4, sc[1]); PutF(q + 8, sc[2]);
      ++n;
    }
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
  ApplyDefaults();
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
// Whole player: the game copies each player's height scale into their pose (Reference.s)
// every frame from a small table, one float per player on court (found next to nothing else
// useful, e.g. at 0xBFC6F764). We find the table once a match - the floats in a row that match
// the poses' height scales - learn which entry feeds which pose by nudging each one, and write
// the game's value times ours there, so the game carries it every frame.
struct HeightTable {
  uint32_t at = 0;              // guest address of entry 0; 0 = not found
  int n = 0;
  float orig[8] = {};
  uint32_t pose[8] = {};        // which pose (LeftFoot.t address) each entry feeds
  float written[8] = {};
};
HeightTable g_heights;          // g_lock

// A player's build as arm bulk, per height-table slot (= the player's slot in the match), set by
// the live player swap: thickness across the upper arms and forearms (the rig's *_Scale joints,
// which nothing hangs off), y and z in the bone's own space (x runs along the bone).
struct Build { float up_y = 1, up_z = 1, fore_y = 1, fore_z = 1; };
Build g_build[8];               // g_lock
bool AnyBuild() {
  for (const Build& b : g_build)
    if (b.up_y != 1 || b.up_z != 1 || b.fore_y != 1 || b.fore_z != 1) return true;
  return false;
}

float RefScale(uint8_t* base, uint32_t a) { return GetF(base + a + PoseOffset(0, 's')); }

// Not under g_lock (it sleeps); returns the table for these poses, or one with at == 0.
HeightTable FindHeights(uint8_t* base, const std::vector<uint32_t>& poses) {
  HeightTable h;
  std::vector<uint32_t> players;
  std::vector<float> want;
  for (const uint32_t a : poses) {
    const uint8_t* t = base + a + PoseOffset(1, 't');
    if (!Readable(base + a + PoseOffset(0, 's'), 4) || (GetF(t) == 0.0f && GetF(t + 8) == 0.0f)) continue;
    players.push_back(a);
    want.push_back(RefScale(base, a));
  }
  const int n = int(players.size());
  if (n < 1 || n > 8) return h;
  auto matches = [&](const uint8_t* q) {   // the n floats at q are exactly the wanted ones, in any order
    std::vector<float> got(static_cast<size_t>(n));
    std::vector<float> w = want;
    for (int i = 0; i < n; ++i) got[size_t(i)] = GetF(q + 4 * i);
    std::sort(got.begin(), got.end());
    std::sort(w.begin(), w.end());
    return got == w;
  };
  uint32_t first_bits;
  std::memcpy(&first_bits, &want[0], 4);
  first_bits = __builtin_bswap32(first_bits);
  uint64_t a = 0x40000000ull;
  while (a < 0xC0000000ull && !h.at) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(base + a, &mbi, sizeof(mbi))) break;
    const uint64_t start = uint64_t(reinterpret_cast<uint8_t*>(mbi.BaseAddress) - base);
    const uint64_t end = std::min<uint64_t>(start + mbi.RegionSize, 0xC0000000ull);
    const bool code = start >= 0x82000000ull && start < 0x83000000ull;
    if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) && !code &&
        (mbi.Protect & 0xFF) != PAGE_READONLY) {
      for (uint64_t x = std::max(start, a); x + 4 * n <= end && !h.at; x += 4) {
        if (std::memcmp(base + x, &first_bits, 4) != 0) continue;
        for (int back = 0; back < n && !h.at; ++back) {
          const uint64_t s0 = x - 4 * uint64_t(back);
          if (s0 < start || s0 + 4 * n > end) continue;
          bool inside_pose = false;   // not one of the poses' own copies
          for (const uint32_t p : poses) inside_pose |= s0 >= p - 400 && s0 < p + 4000;
          if (!inside_pose && matches(base + s0)) h.at = uint32_t(s0);
        }
      }
    }
    if (end <= a) break;
    a = end;
  }
  if (!h.at) return h;
  h.n = n;
  for (int i = 0; i < n; ++i) h.orig[i] = h.written[i] = GetF(base + h.at + 4 * i);
  // which pose each entry feeds: nudge it and watch
  for (int i = 0; i < n; ++i) {
    uint8_t* q = base + h.at + 4 * i;
    const float v = h.orig[i], nudged = v * 1.0005f;
    PutF(q, nudged);
    for (int tries = 0; tries < 10 && !h.pose[i]; ++tries) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      for (const uint32_t p : players)
        if (std::abs(RefScale(base, p) - nudged) < 1e-6f) h.pose[i] = p;
    }
    PutF(q, v);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  int fed = 0;
  for (int i = 0; i < n; ++i) fed += h.pose[i] != 0;
  if (fed == 0) {   // a copy the game doesn't read from (the HUD keeps one): not it
    REXLOG_INFO("body scale: 0x{:08X} looked like the height table but feeds no pose", h.at);
    return HeightTable{};
  }
  REXLOG_INFO("body scale: height table at 0x{:08X}, {} players ({} matched to poses)", h.at, n, fed);
  return h;
}

// Still ours? The game rewrites the table for a new match.
bool HeightsCurrent(uint8_t* base) {   // with g_lock held
  if (!g_heights.at || !Readable(base + g_heights.at, 4 * g_heights.n)) return false;
  for (int i = 0; i < g_heights.n; ++i)
    if (std::abs(GetF(base + g_heights.at + 4 * i) - g_heights.written[i]) > 1e-6f) return false;
  return true;
}

int RoleOfPose(uint8_t* base, uint32_t a) {   // 0 you, 1 teammate, -1 not known from the HUD
  const uint8_t* t = base + a + PoseOffset(1, 't');   // AITrajectory: the player's court position
  return NbaCameraRole(GetF(t), GetF(t + 8));
}

std::set<std::pair<uint32_t, int>> g_written_scale;   // (pose, joint) scales we've set off 1x
std::set<uint32_t> g_ankles_lifted;                    // poses whose ankles we've lifted

int ApplyLive(uint8_t* base) {   // with g_lock held
  // roles first: the HUD gives you and your teammate; the other two players on court are the
  // opponents, in pose order; a pose standing at the very centre is not a player on court
  std::vector<int> roles;
  int next_opponent = 2;
  for (const uint32_t a : g_poses) {
    int role = -1;
    if (PoseOk(base, a)) {
      const uint8_t* t = base + a + PoseOffset(1, 't');
      const bool at_origin = GetF(t) == 0.0f && GetF(t + 8) == 0.0f;
      role = RoleOfPose(base, a);
      if (role < 0 && !at_origin && next_opponent < kRoles) role = next_opponent++;
    }
    roles.push_back(role);
  }
  int n = 0;
  for (size_t k = 0; k < g_poses.size(); ++k) {
    const uint32_t a = g_poses[k];
    if (!PoseOk(base, a)) continue;
    auto scales = Combined(roles[k]);
    // the swapped-in player's build, for the slot whose height entry feeds this pose
    for (int i = 0; i < g_heights.n && i < 8; ++i) {
      if (g_heights.pose[i] != a) continue;
      const Build& b = g_build[i];
      for (const char* side : {"Left", "Right"}) {
        auto up = scales.emplace(std::string(side) + "Arm_Scale", std::array<float, 3>{1, 1, 1}).first;
        up->second[1] *= b.up_y;
        up->second[2] *= b.up_z;
        auto fore = scales.emplace(std::string(side) + "ForeArm_Scale", std::array<float, 3>{1, 1, 1}).first;
        fore->second[1] *= b.fore_y;
        fore->second[2] *= b.fore_z;
      }
    }
    // Only what is changed: a joint left at 1x, and the ankles with no lift, are left as the game
    // has them (writing them anyway - e.g. when only the live swap's arm build was set - took
    // players' legs away mid-animation).
    for (const auto& [joint, sc] : scales) {
      const int j = JointIndex(joint);
      if (j < 0) continue;
      if (sc[0] == 1.0f && sc[1] == 1.0f && sc[2] == 1.0f && !g_written_scale.count({a, j})) continue;
      uint8_t* q = base + a + PoseOffset(j, 's');
      PutF(q, sc[0]); PutF(q + 4, sc[1]); PutF(q + 8, sc[2]);
      if (sc[0] == 1.0f && sc[1] == 1.0f && sc[2] == 1.0f) g_written_scale.erase({a, j});   // back to 1x: done
      else g_written_scale.insert({a, j});
    }
    const float feet = RoleFeet(roles[k]);
    if (feet != 1.0f || g_ankles_lifted.count(a)) {
      PutF(base + a, Lifted(g_ankle_rest[0], feet));
      PutF(base + a + kRightAnkle, Lifted(g_ankle_rest[1], feet));
      if (feet != 1.0f) g_ankles_lifted.insert(a); else g_ankles_lifted.erase(a);
    }
    ++n;
  }
  // whole player: through the game's height table
  if (HeightsCurrent(base)) {
    for (int i = 0; i < g_heights.n; ++i) {
      int role = -1;
      for (size_t k = 0; k < g_poses.size(); ++k)
        if (g_poses[k] == g_heights.pose[i]) role = roles[k];
      const float v = g_heights.orig[i] * RoleBody(role);
      PutF(base + g_heights.at + 4 * i, v);
      g_heights.written[i] = v;
    }
  }
  g_feet = Parts()[kFeetPart].value;
  return n;
}

bool AnyChanged() {   // with g_lock held
  if (AnyBuild()) return true;
  for (const Part& part : Parts())
    if (part.value != 1.0f) return true;
  for (int r = 0; r < kRoles; ++r)
    if (g_role_feet[r] != 1.0f || g_role_body[r] != 1.0f) return true;
  return g_anim_feet != 1.0f || g_anim_body != 1.0f;
}

// NBAJAM_POSE_TEST (tests): "ms:Joint.s=v,Joint.t=k;ms:..." from that time after start, set a
// joint's scale to v, or its translation to k times what it was, in every live pose.
std::map<std::pair<uint32_t, int>, std::array<float, 3>> g_t_rest;   // (pose, joint) -> translation as found
void PoseTest(uint8_t* base) {   // with g_lock held
  static const std::string text = NbaEnv("NBAJAM_POSE_TEST");
  static const uint64_t start = NbaNowMs();
  if (text.empty()) return;
  const uint64_t t = NbaNowMs() - start;
  std::string active;
  size_t at = 0;
  while (at < text.size()) {   // the last step whose time has come
    size_t end = text.find(';', at);
    if (end == std::string::npos) end = text.size();
    const std::string step = text.substr(at, end - at);
    at = end + 1;
    const size_t colon = step.find(':');
    if (colon != std::string::npos && std::strtoull(step.c_str(), nullptr, 10) <= t) active = step.substr(colon + 1);
  }
  static std::string shown;
  if (active != shown) { shown = active; REXLOG_INFO("pose test: {}", active); }
  size_t p = 0;
  while (p < active.size()) {
    size_t e = active.find(',', p);
    if (e == std::string::npos) e = active.size();
    const std::string item = active.substr(p, e - p);
    p = e + 1;
    const size_t dot = item.find('.'), eq = item.find('=');
    if (dot == std::string::npos || eq == std::string::npos) continue;
    const int j = JointIndex(item.substr(0, dot));
    const char kind = item[dot + 1];
    const float v = std::strtof(item.c_str() + eq + 1, nullptr);
    if (j < 0) continue;
    for (const uint32_t a : g_poses) {
      uint8_t* q = base + a + PoseOffset(j, kind);
      if (!Readable(q, 12)) continue;
      if (kind == 's') {
        PutF(q, v); PutF(q + 4, v); PutF(q + 8, v);
      } else if (kind == 't') {
        auto r = g_t_rest.find({a, j});
        if (r == g_t_rest.end()) r = g_t_rest.emplace(std::make_pair(a, j), std::array<float, 3>{GetF(q), GetF(q + 4), GetF(q + 8)}).first;
        for (int k = 0; k < 3; ++k) PutF(q + 4 * k, r->second[size_t(k)] * v);
      }
    }
  }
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
      // The poses are always kept (the camera reads each player's facing from them); memory is
      // searched again only when one stops looking like a pose, or every 10 s for new ones.
      static uint64_t scanned = 0;
      bool valid = !g_poses.empty();
      for (const uint32_t a : g_poses) valid = valid && PoseOk(base, a);
      const bool rescan = !valid || NbaNowMs() - scanned > 10000;
      if (!g_have_sig) continue;
      if (!rescan) {
        if (changed || was_changed) ApplyLive(base);
        was_changed = changed;
        continue;
      }
      scanned = NbaNowMs();
      was_changed = changed;
      std::memcpy(sig0, g_sig[0], 8);
      std::memcpy(sig1, g_sig[1], 8);
    }
    const std::vector<uint32_t> found = ScanPoses(base, sig0, sig1);
    std::unique_lock<std::mutex> g(g_lock);
    std::vector<uint32_t> ok;
    for (const uint32_t a : found)
      if (PoseOk(base, a)) ok.push_back(a);
    if (ok != g_poses) {
      std::string list;
      for (const uint32_t a : ok) list += fmt::format(" 0x{:08X}", a);
      REXLOG_INFO("body scale: {} live pose(s) (LeftFoot.t at{})", ok.size(), list);
    }
    g_poses = ok;
    const bool find = !HeightsCurrent(base) && !ok.empty();
    if (find) {   // a new match (or none found yet): look for the height table, without the lock
      g_heights = HeightTable{};
      const std::vector<uint32_t> poses = ok;
      g.unlock();
      HeightTable h = FindHeights(base, poses);
      g.lock();
      g_heights = h;
    }
    ApplyLive(base);
    PoseTest(base);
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

bool g_settings_pending = false;   // g_lock: loaded values to apply once the rig is set up

void NbaBodySetBuild(int slot, float up_y, float up_z, float fore_y, float fore_z) {
  std::lock_guard<std::mutex> g(g_lock);
  if (slot < 0 || slot >= 8) return;
  g_build[slot] = {up_y, up_z, fore_y, fore_z};
  StartLive();
  REXLOG_INFO("body scale: slot {} arms x{:.2f}/{:.2f}, forearms x{:.2f}/{:.2f}", slot, up_y, up_z, fore_y, fore_z);
}

void NbaBodyResetAll() {
  std::lock_guard<std::mutex> g(g_lock);
  for (Part& part : Parts()) part.value = 1.0f;
  for (int r = 0; r < kRoles; ++r) g_role_feet[r] = g_role_body[r] = 1.0f;
  g_anim_feet = g_anim_body = 1.0f;
  g_foot_shape[0] = 0.5f; g_foot_shape[1] = 1.0f; g_foot_shape[2] = 1.0f;
  g_settings_pending = false;
  ApplyDefaults();
  FeetChanged(1.0f);
  ApplyLive(reinterpret_cast<uint8_t*>(NbaGuestBase()));
  REXLOG_INFO("body scale: everything reset");
}


void NbaBodySettings(bool save) {
  std::lock_guard<std::mutex> g(g_lock);
  bool any = false;
  for (Part& part : Parts()) {
    std::string key = "body.";
    for (const char* c = part.label; *c; ++c) key += *c == ' ' ? '_' : char(std::tolower(static_cast<unsigned char>(*c)));
    const float before = part.value;
    NbaSettingF(save, key, part.value);
    any |= part.value != before;
  }
  for (int i = 0; i < 3; ++i) NbaSettingF(save, "body.foot_shape." + std::to_string(i), g_foot_shape[i]);
  for (int r = 0; r < kRoles; ++r) {
    const float f = g_role_feet[r], b = g_role_body[r];
    NbaSettingF(save, "body.player" + std::to_string(r + 1) + ".feet", g_role_feet[r]);
    NbaSettingF(save, "body.player" + std::to_string(r + 1) + ".size", g_role_body[r]);
    any |= g_role_feet[r] != f || g_role_body[r] != b;
  }
  if (!save && any) g_settings_pending = true;
}

void NbaBodyTick() {
  // NBAJAM_BODY="Feet=2,Hands=1.5" (labels up to the first space or bracket, any case):
  // applied once, a little after the rig set-up has stored its defaults.
  {
    std::lock_guard<std::mutex> g(g_lock);
    if (!g_slots.empty() && NbaNowMs() - g_last_record > 2000) {
      StartLive();
      if (g_settings_pending) {   // the saved sizes, now the rig is ready for them
        g_settings_pending = false;
        const int n = ApplyDefaults();
        FeetChanged(Parts()[kFeetPart].value);
        REXLOG_INFO("body scale: saved sizes applied ({} slots)", n);
      }
    }
  }
  static const bool shape = [] {
    const std::string t = NbaEnv("NBAJAM_FOOT_SHAPE");
    if (!t.empty()) std::sscanf(t.c_str(), "%f,%f,%f", &g_foot_shape[0], &g_foot_shape[1], &g_foot_shape[2]);
    return true;
  }();
  (void)shape;
  // NBAJAM_RIG_SET="ms|Key=v,..." (tests): at ms after start, every recorded default slot named
  // Key ("Ball.s") set to v,v,v - any rig (ball, stanchion, player).
  {
    static const std::string rig = NbaEnv("NBAJAM_RIG_SET");
    static bool rig_done = false;
    static const uint64_t t0 = NbaNowMs();
    if (!rig_done && !rig.empty() && NbaNowMs() - t0 >= std::strtoull(rig.c_str(), nullptr, 10)) {
      rig_done = true;
      std::lock_guard<std::mutex> g(g_lock);
      uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
      std::string rest = rig.substr(rig.find('|') + 1);
      size_t at = 0;
      while (at < rest.size()) {
        size_t end = rest.find(',', at);
        if (end == std::string::npos) end = rest.size();
        const std::string item = rest.substr(at, end - at);
        at = end + 1;
        const size_t eq = item.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = item.substr(0, eq);
        const float v = std::strtof(item.c_str() + eq + 1, nullptr);
        auto it = g_slots.find(key);
        if (it == g_slots.end()) { REXLOG_INFO("rig set: {} not recorded", key); continue; }
        for (const auto& [self, index] : it->second) {
          const uint32_t values = GetU(base + self + 64);
          uint8_t* q = base + values + 16 * index;
          REXLOG_INFO("rig set: {} (0x{:08X} #{}) {:.2f} -> {:.2f}", key, self, index, GetF(q), v);
          PutF(q, v); PutF(q + 4, v); PutF(q + 8, v);
        }
      }
    }
  }
  // NBAJAM_RIG_FIND="ms|selfhex|n" (tests): the live copies of a rig's first n defaults (16 bytes
  // each) - every 16-byte-aligned place in memory where most of them match.
  {
    static const std::string spec = NbaEnv("NBAJAM_RIG_FIND");
    static bool find_done = false;
    static const uint64_t t0 = NbaNowMs();
    if (!find_done && !spec.empty() && NbaNowMs() - t0 >= std::strtoull(spec.c_str(), nullptr, 10)) {
      find_done = true;
      unsigned self = 0, n = 0;
      std::sscanf(spec.c_str() + spec.find('|') + 1, "%x|%u", &self, &n);
      std::thread([self, n] {
        uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
        const uint32_t values = GetU(base + self + 64);
        std::vector<uint8_t> def(base + values, base + values + 16 * n);
        for (unsigned i = 0; i < n; ++i)
          REXLOG_INFO("rig find: default {} = {:.4f} {:.4f} {:.4f} {:.4f} ({:08X} {:08X} {:08X} {:08X})", i,
                      GetF(base + values + 16 * i), GetF(base + values + 16 * i + 4), GetF(base + values + 16 * i + 8),
                      GetF(base + values + 16 * i + 12), GetU(base + values + 16 * i), GetU(base + values + 16 * i + 4),
                      GetU(base + values + 16 * i + 8), GetU(base + values + 16 * i + 12));
        int found = 0;
        for (uint64_t a = 0x40000000ull; a < 0xC0000000ull;) {
          MEMORY_BASIC_INFORMATION mi{};
          if (!VirtualQuery(base + a, &mi, sizeof(mi))) break;
          const uint64_t end = uint64_t(reinterpret_cast<uint8_t*>(mi.BaseAddress) - base) + mi.RegionSize;
          if (mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) && (a < 0x70000000ull || a >= 0x80000000ull))
            for (uint64_t p = a; p + 16 * n <= end && p + 16 * n <= 0xC0000000ull; p += 16) {
              if (p == values) continue;
              unsigned same = 0;
              for (unsigned i = 0; i < n; ++i) same += std::memcmp(base + p + 16 * i, def.data() + 16 * i, 12) == 0;
              if (same * 2 >= n && ++found <= 30) {
                std::string w;
                for (unsigned i = 0; i < n; ++i) {
                  char b[40];
                  std::snprintf(b, sizeof(b), " [%u %.2f %.2f %.2f]", i, GetF(base + p + 16 * i), GetF(base + p + 16 * i + 4), GetF(base + p + 16 * i + 8));
                  w += b;
                }
                REXLOG_INFO("rig find: copy at 0x{:08X} ({}/{} same):{}", uint32_t(p), same, n, w);
              }
            }
          a = end > a ? end : a + 0x1000;
        }
        REXLOG_INFO("rig find: {} copies of 0x{:08X}'s defaults (0x{:08X})", found, self, values);
      }).detach();
    }
  }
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
      const int n = ApplyDefaults();
      if (&part == &Parts()[kFeetPart]) FeetChanged(value);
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
      ApplyDefaults();
      if (&part == &Parts()[kFeetPart]) FeetChanged(part.value);
      any_changed = true;
    }
    ImGui::PopID();
  }
  ImGui::SeparatorText("Per player on court");
  if (ImGui::BeginTable("##roles", 3, ImGuiTableFlags_SizingStretchProp)) {
    ImGui::TableSetupColumn("player", ImGuiTableColumnFlags_WidthFixed, 90.0f);
    ImGui::TableSetupColumn("feet");
    ImGui::TableSetupColumn("size");
    for (int r = 0; r < kRoles; ++r) {
      ImGui::PushID(r);
      ImGui::TableNextRow();
      ImGui::TableSetColumnIndex(0);
      ImGui::TextUnformatted(kRoleNames[r]);
      ImGui::TableSetColumnIndex(1);
      ImGui::SetNextItemWidth(-1);
      any_changed |= ImGui::SliderFloat("##feet", &g_role_feet[r], 0.3f, 3.0f, "feet %.2fx");
      ImGui::TableSetColumnIndex(2);
      ImGui::SetNextItemWidth(-1);
      any_changed |= ImGui::SliderFloat("##size", &g_role_body[r], 0.3f, 2.5f, "size %.2fx");
      ImGui::PopID();
    }
    ImGui::EndTable();
  }
  ImGui::TextDisabled("You and your teammate come from the HUD; on top of the sliders above.");
  if (ImGui::Button("Reset body parts")) {
    for (Part& part : Parts()) part.value = 1.0f;
    for (int r = 0; r < kRoles; ++r) g_role_feet[r] = g_role_body[r] = 1.0f;
    ApplyDefaults();
    FeetChanged(1.0f);
    any_changed = true;
  }
  if (any_changed) ApplyLive(reinterpret_cast<uint8_t*>(NbaGuestBase()));
  if (g_poses.empty())
    ImGui::TextDisabled("Shows once players are on court (looked for every 2 s while a part isn't 1x).");
  else
    ImGui::TextDisabled("Live on %d player pose(s).", int(g_poses.size()));
}

void NbaBodyAnimate(float feet, float body) {
  std::lock_guard<std::mutex> g(g_lock);
  if (feet == g_anim_feet && body == g_anim_body) return;
  g_anim_feet = feet;
  g_anim_body = body;
  ApplyLive(reinterpret_cast<uint8_t*>(NbaGuestBase()));
}

bool NbaBodyFacing(float x, float z, float* fx, float* fz) {
  std::lock_guard<std::mutex> g(g_lock);
  uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
  uint32_t best = 0;
  float best_d = 2.0f * 2.0f;
  for (const uint32_t a : g_poses) {
    const uint8_t* t = base + a + PoseOffset(1, 't');
    if (!Readable(t - 16, 32)) continue;
    const float dx = GetF(t) - x, dz = GetF(t + 8) - z;
    if (dx * dx + dz * dz < best_d) { best_d = dx * dx + dz * dz; best = a; }
  }
  if (!best) return false;
  // AITrajectory's rotation: its local +x is where the player faces (checked against running)
  const uint8_t* q = base + best + PoseOffset(1, 'q');
  const float qx = GetF(q), qy = GetF(q + 4), qz = GetF(q + 8), qw = GetF(q + 12);
  const float vx = 1.0f - 2.0f * (qy * qy + qz * qz);   // (1,0,0) rotated: x and z
  const float vz = 2.0f * (qx * qz - qw * qy);
  const float n = std::sqrt(vx * vx + vz * vz);
  if (!(n > 0.1f)) return false;
  *fx = vx / n;
  *fz = vz / n;
  return true;
}
