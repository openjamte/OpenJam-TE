// NBA JAM: On Fire Edition - in-game camera control.
//
// Every render pass set up by sub_8280AF58 copies its view matrix from renderer+656 (r30) into
// the pass record, from where it goes to the shaders. The matrix is row-major, row-vector
// convention, big-endian floats: column 0 = camera right, 1 = up, 2 = back (the camera looks
// down -z), row 3 = translation; the eye is -t * R^T. Hooking just before the copy, we
// replace it:
//
// - the gameplay camera's passes (eye where the game's camera is) get our camera;
// - passes that draw its mirror image (floor reflections: eye at -y) get the same change
//   through their mirror transform: V' = V * inverse(V_game) * V_ours;
// - anything else (shadows, menus, portraits) is left alone.
//
// The free camera is flown from the live tweaks overlay (F10 panel): numpad 8/5/4/6 move,
// 7/9 down/up, Shift faster, right mouse drag to look. NBAJAM_CAMERA=log logs the passes.

#include "camera.h"
#include "settings.h"
#include "live_tweaks.h"
#include <rex/input/input.h>
#include "body_scale.h"
#include "scripted_input.h"
#include "guest_base.h"
#include "host.h"
#include "live_pose.h"
#include "render_capture.h"
#include "live_render.h"
#include "draw_hook.h"

#include <imgui.h>
#include <rex/logging.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

bool Readable(const void* p, size_t n) {
  MEMORY_BASIC_INFORMATION mbi{};
  if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
  if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
  return reinterpret_cast<const uint8_t*>(p) + n <=
         reinterpret_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
}

float GetF(const uint8_t* p) {
  uint32_t w;
  std::memcpy(&w, p, 4);
  w = __builtin_bswap32(w);
  float f;
  std::memcpy(&f, &w, 4);
  return f;
}

void PutF(uint8_t* p, float f) {
  uint32_t w;
  std::memcpy(&w, &f, 4);
  w = __builtin_bswap32(w);
  std::memcpy(p, &w, 4);
}

struct View {
  float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  void Load(const uint8_t* p) { for (int i = 0; i < 16; ++i) m[i] = GetF(p + 4 * i); }
  void Store(uint8_t* p) const { for (int i = 0; i < 16; ++i) PutF(p + 4 * i, m[i]); }
  float R(int r, int c) const { return m[r * 4 + c]; }
  bool Plausible() const {
    if (std::abs(m[3]) > 1e-3f || std::abs(m[7]) > 1e-3f || std::abs(m[11]) > 1e-3f) return false;
    if (std::abs(m[15] - 1.0f) > 1e-3f) return false;
    for (int r = 0; r < 3; ++r) {
      const float n = R(r, 0) * R(r, 0) + R(r, 1) * R(r, 1) + R(r, 2) * R(r, 2);
      if (!(std::abs(n - 1.0f) < 1e-2f)) return false;
    }
    return true;
  }
  void Eye(float e[3]) const {
    for (int i = 0; i < 3; ++i) e[i] = -(m[12] * R(i, 0) + m[13] * R(i, 1) + m[14] * R(i, 2));
  }
  // Inverse of a rigid view: [R 0; t 1]^-1 = [R^T 0; -t R^T 1].
  View Inverse() const {
    View o;
    for (int i = 0; i < 3; ++i)
      for (int j = 0; j < 3; ++j) o.m[i * 4 + j] = R(j, i);
    float e[3];
    Eye(e);
    o.m[12] = e[0]; o.m[13] = e[1]; o.m[14] = e[2];
    o.m[3] = o.m[7] = o.m[11] = 0; o.m[15] = 1;
    return o;
  }
  View operator*(const View& b) const {
    View o;
    for (int i = 0; i < 4; ++i)
      for (int j = 0; j < 4; ++j) {
        float s = 0;
        for (int k = 0; k < 4; ++k) s += m[i * 4 + k] * b.m[k * 4 + j];
        o.m[i * 4 + j] = s;
      }
    return o;
  }
};

// A camera as eye + yaw (about y; 0 looks down +z) + pitch (up positive).
struct Cam {
  float eye[3] = {0, 26, 89};
  float yaw = 3.14159265f, pitch = -0.22f;
  void Forward(float f[3]) const {
    f[0] = std::sin(yaw) * std::cos(pitch);
    f[1] = std::sin(pitch);
    f[2] = std::cos(yaw) * std::cos(pitch);
  }
  View ToView() const {
    float f[3];
    Forward(f);
    const float back[3] = {-f[0], -f[1], -f[2]};
    // right = up_world x back, up = back x right
    float right[3] = {back[2], 0.0f, -back[0]};
    const float rn = std::sqrt(right[0] * right[0] + right[2] * right[2]);
    right[0] /= rn; right[2] /= rn;
    const float up[3] = {back[1] * right[2] - back[2] * right[1], back[2] * right[0] - back[0] * right[2],
                         back[0] * right[1] - back[1] * right[0]};
    const float* axis[3] = {right, up, back};
    View v;
    for (int j = 0; j < 3; ++j) {
      for (int i = 0; i < 3; ++i) v.m[i * 4 + j] = axis[j][i];
      v.m[12 + j] = -(eye[0] * axis[j][0] + eye[1] * axis[j][1] + eye[2] * axis[j][2]);
    }
    v.m[3] = v.m[7] = v.m[11] = 0;
    v.m[15] = 1;
    return v;
  }
  static Cam FromView(const View& v) {
    Cam c;
    v.Eye(c.eye);
    const float f[3] = {-v.R(0, 2), -v.R(1, 2), -v.R(2, 2)};
    c.pitch = std::asin(std::fmax(-1.0f, std::fmin(1.0f, f[1])));
    c.yaw = std::atan2(f[0], f[2]);
    return c;
  }
};

enum Mode { kGame = 0, kFree = 1, kFirst = 2, kBehind = 3, kView = 4, kDunk = 5 };

// Player objects (from the overlay): world position of the hips at +0x840 and a point higher
// up the body at +0x850 (x y z w, big-endian). The head is ~8 units above the hips.
// Where in the object: +0x840 in most matches, +0x950 in one with the Mavericks mascot (the
// layout moves with the rosters loaded), so it's found by its shape - see FindHips.
uint32_t g_hips = 0;   // guarded by g_lock; 0 = not found yet
constexpr uint32_t kHeadScale = 0x104;
std::vector<std::pair<std::string, uint32_t>> g_players;   // guarded by g_lock
int g_follow = -1;                   // which body first person / behind follows; -1 = yours (auto)
int g_view = 0;                      // which set view (Views mode); g_lock
float g_face[2] = {0.0f, -1.0f};     // smoothed facing (x, z)
float g_last_hips[3] = {0, 0, 0};
bool g_have_hips = false;
uint32_t g_hidden_head = 0;          // player whose head we shrank for first person
float g_hidden_scale = 1.0f;

std::mutex g_lock;
std::atomic<int> g_mode{kGame};
std::atomic<bool> g_cam_mode{false};     // camera mode: both sticks fly the camera
std::atomic<bool> g_cam_pause{true};     // ...with the game paused (its own pause, START)
std::atomic<int> g_press_start{0};       // frames left to hold START for the game
Cam g_free;               // the free camera (guarded by g_lock)
View g_game;              // the game's gameplay camera, as last seen (guarded)
View g_written;           // what we last wrote, so it isn't mistaken for the game's camera
View g_param_last;        // what we last wrote into the view parameter
// The last few cameras we wrote, from either place that writes: one of these coming back
// must never be taken for the game's camera (with a camera-mode offset that fed on itself and
// flew the camera off into the dark until the game's camera moved).
View g_recent[8];
int g_recent_n = 0, g_recent_at = 0;
void Remember(const View& v) {
  g_recent[g_recent_at] = v;
  g_recent_at = (g_recent_at + 1) % 8;
  if (g_recent_n < 8) ++g_recent_n;
}
bool OursRecently(const View& v) {
  for (int i = 0; i < g_recent_n; ++i) {
    const View& w = g_recent[i];
    bool same = true;
    for (int k = 0; k < 16 && same; ++k) same = std::abs(v.m[k] - w.m[k]) < 1e-3f;
    if (same) return true;
  }
  return false;
}
bool g_have_written = false;
bool g_have_game = false;
std::atomic<uint64_t> g_game_seen_at{0};   // when the match camera was last seen (NbaCameraInMatch)
std::atomic<uint32_t> g_replaced{0}, g_mirrored{0};

// The game's camera shader parameters: a table found through the global at 0x82BCFBF0;
// each entry points at a parameter whose current value is at +76. +0xDC projection,
// +0xE0 view, +0xE8 camera position (x y z, w kept), +0xEC (view x projection) transposed.
constexpr uint32_t kParamTable = 0x82BCFBF0;

uint32_t GetU(const uint8_t* p) {
  uint32_t w;
  std::memcpy(&w, p, 4);
  return __builtin_bswap32(w);
}

void PutU(uint8_t* p, uint32_t v) {
  v = __builtin_bswap32(v);
  std::memcpy(p, &v, 4);
}

uint8_t* Param(uint8_t* base, uint32_t table, uint32_t off) {
  if (!Readable(base + table + off, 4)) return nullptr;
  const uint32_t param = GetU(base + table + off);
  if (param < 0x40000000u || !Readable(base + param + 76, 4)) return nullptr;
  const uint32_t buf = GetU(base + param + 76);
  if (buf < 0x40000000u || !Readable(base + buf, 64)) return nullptr;
  return base + buf;
}

// The game's camera keeps its state in these parameters, so while we fly it the game's camera
// is frozen at our view; leaving free mode puts back what it had when we took over (once, on
// the render thread), and it carries on from there.
float g_fov = 0.0f;              // free camera's horizontal field of view in degrees; 0 = the game's
bool g_entered = false;          // guarded by g_lock
bool g_give_back = false;
uint8_t g_enter[4][64];
uint8_t* g_enter_at[4] = {nullptr, nullptr, nullptr, nullptr};

void GiveBack() {   // with g_lock held, on the render thread
  if (!g_give_back) return;
  g_give_back = false;
  if (!g_entered) return;
  std::memcpy(g_enter_at[0], g_enter[0], 64);
  std::memcpy(g_enter_at[1], g_enter[1], 16);
  std::memcpy(g_enter_at[2], g_enter[2], 64);
  if (g_enter_at[3]) std::memcpy(g_enter_at[3], g_enter[3], 64);
  g_entered = false;
}

bool g_borrowed = false;        // guarded by g_lock
uint8_t g_saved[3][64];
uint8_t* g_saved_at[3] = {nullptr, nullptr, nullptr};
// How the dunk cam shows it: circling, from the side, from behind, or from the rim.
enum DunkStyle { kDunkOrbitStyle, kDunkSide, kDunkRear, kDunkRim, kDunkEyes, kDunkStyles };
int g_dunk_style = kDunkSide;   // g_lock

// Our camera into the game's camera parameters (view, position, view x projection).
void WriteParams(uint8_t* base, const View& ours) {
  Remember(ours);
  if (!Readable(base + kParamTable, 4)) return;
  const uint32_t table = GetU(base + kParamTable);
  if (table < 0x40000000u) return;
  uint8_t* proj = Param(base, table, 0xDC);
  uint8_t* view = Param(base, table, 0xE0);
  uint8_t* eye = Param(base, table, 0xE8);
  uint8_t* vp = Param(base, table, 0xEC);
  if (!proj || !view || !eye || !vp) return;
  View p;
  p.Load(g_entered ? g_enter[3] : proj);   // the game's own lens, as it was when we took over
  const int mode_now = g_mode.load();
  const float fov = g_fov > 1.0f ? g_fov
                    : (mode_now == kFirst || mode_now == kBehind) ? 70.0f
                    : mode_now == kView ? (g_view <= 1 ? 110.0f : 60.0f)   // the rim views are wide
                    : mode_now == kDunk ? (g_dunk_style == kDunkRim ? 100.0f : 60.0f) : 0.0f;   // the rim's wide
  if (fov > 1.0f && p.m[0] > 0.0f) {
    // horizontal scale = 1 / tan(fov / 2); the vertical keeps the game's aspect ratio
    const float sx = 1.0f / std::tan(fov * 0.5f / 57.2958f);
    const float aspect = p.m[5] / p.m[0];
    p.m[0] = sx;
    p.m[5] = sx * aspect;
  }
  p.Store(proj);
  // The game's camera also reads its own state back from these, so they're borrowed: saved
  // here, ours written for the scene, and the game's put back when the scene is done
  // (NbaCameraSceneDone). Saved once per scene - later passes keep the first copy.
  // NBAJAM_CAMERA_PARAMS (tests): which parameters to write - any of view,eye,vp (default all)
  // - and NBAJAM_CAMERA_RESTORE=1 to put the game's back at the end of the scene function.
  static const std::string which = [] { std::string w = NbaEnv("NBAJAM_CAMERA_PARAMS"); return w.empty() ? std::string("view,eye,vp") : w; }();
  static const bool restore = NbaEnvOn("NBAJAM_CAMERA_RESTORE");
  {
    // The game writes its live camera here every frame; whatever isn't our own last write is
    // the game's camera now (so handing back, and "back to the game camera", use where it is).
    View cur;
    cur.Load(view);
    if (cur.Plausible() && std::memcmp(cur.m, g_param_last.m, sizeof(cur.m)) != 0) {
      float ce[3];
      cur.Eye(ce);
      if (ce[1] > 8.0f && std::abs(cur.R(1, 0)) < 1e-3f && !OursRecently(cur)) g_game = cur;
    }
  }
  if (!g_entered) {                 // the game's own values, from the moment free mode began
    std::memcpy(g_enter[0], view, 64);
    std::memcpy(g_enter[1], eye, 16);
    std::memcpy(g_enter[2], vp, 64);
    std::memcpy(g_enter[3], proj, 64);
    g_enter_at[0] = view; g_enter_at[1] = eye; g_enter_at[2] = vp; g_enter_at[3] = proj;
    g_entered = true;
  }
  if (restore && !g_borrowed) {
    std::memcpy(g_saved[0], view, 64);
    std::memcpy(g_saved[1], eye, 16);
    std::memcpy(g_saved[2], vp, 64);
    g_saved_at[0] = view; g_saved_at[1] = eye; g_saved_at[2] = vp;
    g_borrowed = true;
  }
  if (which.find("view") != std::string::npos) {
    ours.Store(view);
    g_param_last.Load(view);       // exactly the bytes now in the parameter
  }
  const View m = ours * p;
  if (which.find("vp") != std::string::npos)
    for (int i = 0; i < 4; ++i)
      for (int j = 0; j < 4; ++j) PutF(vp + 4 * (i * 4 + j), m.m[j * 4 + i]);   // transposed
  if (which.find("eye") != std::string::npos) {
    float e[3];
    ours.Eye(e);
    for (int i = 0; i < 3; ++i) PutF(eye + 4 * i, e[i]);
  }
}


// First person / behind the player: place g_free from the followed player's body, and keep
// that player's photo head out of the lens in first person (head scale ~0, restored after).
void ShowHead(uint8_t* base) {   // with g_lock held
  if (!g_hidden_head) return;
  if (Readable(base + g_hidden_head + kHeadScale, 4)) PutF(base + g_hidden_head + kHeadScale, g_hidden_scale);
  g_hidden_head = 0;
}

// The overlay's player objects (the named ones, with the head scale) don't keep the live
// position; a second set of objects of the same class does - the "bodies", allocated just
// below them (or above, in some matches). Which body is which named player: see BodyName.
std::vector<uint32_t> g_bodies;   // guarded by g_lock

void FindBodies(uint8_t* base, std::vector<uint32_t> named) {   // from the overlay's draw: keep it quick
  const uint64_t t0 = NbaNowMs();
  std::vector<uint32_t> bodies;
  if (!named.empty()) {
    std::sort(named.begin(), named.end());
    const uint32_t lowest = named.front();
    if (Readable(base + lowest, 4)) {
      const uint32_t vtable = GetU(base + lowest);
      // One VirtualQuery per region, not per address: asking 16k times took seconds, and this
      // runs from the overlay's draw (the game stopped drawing while it retried on loading).
      const uint8_t* ok_lo = nullptr;
      const uint8_t* ok_hi = nullptr;
      const uint8_t* bad_lo = nullptr;
      const uint8_t* bad_hi = nullptr;
      auto readable = [&](const uint8_t* p, size_t n) {
        if (p >= ok_lo && p + n <= ok_hi) return true;
        if (p >= bad_lo && p < bad_hi) return false;
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(p, &mbi, sizeof(mbi))) return false;
        const uint8_t* lo = reinterpret_cast<const uint8_t*>(mbi.BaseAddress);
        if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
          bad_lo = lo;
          bad_hi = lo + mbi.RegionSize;
          return false;
        }
        ok_lo = lo;
        ok_hi = lo + mbi.RegionSize;
        return p + n <= ok_hi;
      };
      // Bodies are objects of the same class cands the named players: usually all just below them,
      // in some matches all just above, and in some split round them. Every one within reach
      // either side, the nearest ones taken.
      const uint32_t highest = named.back();
      std::vector<std::pair<uint32_t, uint32_t>> cands;   // (distance to the named block, address)
      for (uint32_t a = lowest - 0x40000; a < highest + 0x40000; a += 16) {
        if (!readable(base + a, 0x900)) continue;
        if (GetU(base + a) != vtable) continue;
        if (std::find(named.begin(), named.end(), a) != named.end()) continue;
        const uint32_t d = a < lowest ? lowest - a : a > highest ? a - highest : 0;
        cands.emplace_back(d, a);
      }
      // as before when they're all on one side (below first); else the nearest
      std::vector<uint32_t> below, above;
      for (const auto& [d, at] : cands) (at < lowest ? below : above).push_back(at);
      auto nearest_first = [](std::vector<uint32_t>& v, bool down) {
        std::sort(v.begin(), v.end());
        if (down) std::reverse(v.begin(), v.end());
      };
      nearest_first(below, true);
      nearest_first(above, false);
      if (below.size() >= named.size()) {
        bodies.assign(below.begin(), below.begin() + long(named.size()));
      } else if (above.size() >= named.size()) {
        bodies.assign(above.begin(), above.begin() + long(named.size()));
      } else if (cands.size() >= named.size()) {
        std::sort(cands.begin(), cands.end());
        for (size_t i = 0; i < named.size(); ++i) bodies.push_back(cands[i].second);
      }
    }
  }
  std::sort(bodies.begin(), bodies.end());
  REXLOG_INFO("camera follow: {} players, {} bodies ({} ms)", named.size(), bodies.size(), NbaNowMs() - t0);
  std::lock_guard<std::mutex> g(g_lock);
  if (bodies != g_bodies) g_hips = 0;
  g_bodies = bodies;
}

// The position field: hips (x y z) with the chest point 16 bytes on, a little higher, and the
// same hips again 0x630 bytes earlier. Looked for in every body; taken when two agree (players
// standing at the origin during loading don't count).
void FindHips(uint8_t* base) {   // with g_lock held
  if (g_hips || g_bodies.size() < 2) return;
  static uint64_t last = 0;
  if (NbaNowMs() - last < 500) return;
  last = NbaNowMs();
  std::vector<uint32_t> found;
  for (uint32_t obj : g_bodies) {
    if (!Readable(base + obj, 0xEE0)) return;
    for (uint32_t o = 0x700; o + 32 <= 0xEE0; o += 16) {
      const uint8_t* p = base + obj + o;
      const float x = GetF(p), y = GetF(p + 4), z = GetF(p + 8), cy = GetF(p + 20);
      if (!(y > 1.0f && y < 10.0f && cy - y > 0.8f && cy - y < 6.0f)) continue;
      if (!(std::abs(x) < 80.0f && std::abs(z) < 50.0f && std::abs(x) + std::abs(z) > 0.5f)) continue;
      if (std::memcmp(p, p - 0x630, 12) != 0) continue;
      found.push_back(o);
      break;
    }
  }
  for (size_t i = 0; i < found.size(); ++i)
    if (std::count(found.begin(), found.end(), found[i]) >= 2) {
      g_hips = found[i];
      REXLOG_INFO("camera follow: positions at +0x{:X}", g_hips);
      return;
    }
}

// Which body is which named player isn't knowable from memory order: it differs between
// matches (seen from straight above with NBAJAM_CAMERA_TOP), so bodies are shown by number.
std::string BodyName(int i) { return "player " + std::to_string(i + 1); }

// "Your player". First from the HUD (below); failing that, the body that moves the way the left
// stick points: each body's step is compared with the stick turned into the court by the game
// camera's heading; the scores decay, and the pick only changes when another is clearly ahead.
constexpr uint32_t kP1Slot = 0x7060BD7C;
constexpr uint32_t kSlotPos[2] = {0x7060D040, 0x7060D8E0};
std::vector<float> g_score;
std::vector<std::array<float, 3>> g_prev;
int g_auto = 0;

void TrackYours(uint8_t* base) {   // with g_lock held, on the render thread
  const size_t n = g_bodies.size();
  if (g_score.size() != n) {
    g_score.assign(n, 0.0f);
    g_prev.assign(n, {0, 0, 0});
    g_auto = 0;
  }
  // The HUD knows. Its draw table at kP1Slot holds 4 x the HUD slot of the player P1 controls,
  // and further on it keeps where each of the human side's two slots is on the court (x at
  // kSlotPos[s], z 8 bytes on) - the same addresses in every match tested. Your player is the
  // body standing there. The stick heuristic below is only the fallback.
  if (g_hips && Readable(base + kP1Slot, 1)) {
    const uint8_t f = base[kP1Slot];
    if (f == 0 || f == 4) {
      const uint32_t at = kSlotPos[f / 4];
      if (Readable(base + at, 12)) {
        const float px = GetF(base + at), pz = GetF(base + at + 8);
        int best = -1;
        float best_d = 4.0f;   // within 2 units
        for (size_t i = 0; i < n; ++i) {
          if (!Readable(base + g_bodies[i] + g_hips, 12)) continue;
          const float dx = GetF(base + g_bodies[i] + g_hips) - px, dz = GetF(base + g_bodies[i] + g_hips + 8) - pz;
          if (dx * dx + dz * dz < best_d) { best_d = dx * dx + dz * dz; best = int(i); }
        }
        if (best >= 0) {
          g_auto = best;
          return;
        }
      }
    }
  }
  // This runs for every render pass (several a frame), so sample on a clock: every 250 ms each
  // body's step since the last sample is set against where the stick points now.
  static uint64_t last = 0;
  static bool primed = false;
  const uint64_t now = NbaNowMs();
  if (now - last < 250) return;
  last = now;
  float sx, sy;
  NbaPadLeftStick(&sx, &sy);
  const float mag = std::sqrt(sx * sx + sy * sy);
  float dir[2] = {0, 0};
  if (mag > 0.5f && g_have_game) {
    Cam gc = Cam::FromView(g_game);
    float f[3];
    gc.Forward(f);
    const float fn = std::sqrt(f[0] * f[0] + f[2] * f[2]) + 1e-6f;
    const float fx = f[0] / fn, fz = f[2] / fn;
    const float rx = -fz, rz = fx;   // as the free camera's numpad 6
    dir[0] = (rx * sx + fx * sy) / mag;
    dir[1] = (rz * sx + fz * sy) / mag;
  }
  static const bool log_auto = NbaEnvOn("NBAJAM_CAMERA_AUTO_LOG");
  std::string steps;
  for (size_t i = 0; i < n; ++i) {
    const uint32_t obj = g_bodies[i];
    if (!obj || !g_hips || !Readable(base + obj + g_hips, 12)) continue;
    std::array<float, 3> h = {GetF(base + obj + g_hips), GetF(base + obj + g_hips + 4), GetF(base + obj + g_hips + 8)};
    const float vx = h[0] - g_prev[i][0], vz = h[2] - g_prev[i][2];
    g_prev[i] = h;
    if (!primed) continue;
    const float sp = std::sqrt(vx * vx + vz * vz);
    g_score[i] *= 0.9f;
    if (dir[0] != 0 || dir[1] != 0) {
      float c = 0;
      if (sp > 0.4f && sp < 30.0f) c = (vx * dir[0] + vz * dir[1]) / sp;   // moving: how well it agrees
      else c = -0.5f;                                                     // still while the stick is pushed
      g_score[i] += c;
      if (log_auto) {
        char buf[80];
        std::snprintf(buf, sizeof(buf), " [%zu step %.1f,%.1f agree %.2f]", i, vx, vz, c);
        steps += buf;
      }
    }
  }
  primed = true;
  int best = 0;
  for (size_t i = 1; i < n; ++i)
    if (g_score[i] > g_score[best]) best = int(i);
  if (g_auto >= int(n)) g_auto = 0;
  if (best != g_auto && g_score[best] > 1.5f && g_score[best] > g_score[g_auto] + 2.0f) g_auto = best;
  if (log_auto && !steps.empty())
    REXLOG_INFO("camera auto: stick ({:.2f} {:.2f}) court dir ({:.2f} {:.2f}) yours {}{}", sx, sy, dir[0], dir[1],
                g_auto, steps);
}

// Right stick: look around / orbit, springing back when let go.
float g_look_yaw = 0.0f, g_look_pitch = 0.0f;   // g_lock
bool g_fp_eyes = true;                           // g_lock: first person from the eyes, not over the shoulder
// g_lock: a nudge for the back-of-head picture, as a part of the head picture: right and up. The
// card itself is put on the neck by PlaceHead; this is only for a sheet whose back drawing is off.
constexpr float kBackDx = 0.0f, kBackDy = 0.0f;
float g_back_dx = kBackDx, g_back_dy = kBackDy;
void UpdateLook() {   // with g_lock held, every pass
  static uint64_t last = 0;
  const uint64_t now = NbaNowMs();
  const float dt = last ? std::fmin(0.1f, float(now - last) / 1000.0f) : 0.0f;
  last = now;
  float rx, ry;
  NbaPadRightStick(&rx, &ry);
  if (g_cam_mode.load()) rx = ry = 0;   // camera mode: the sticks move the camera instead
  const bool active = std::abs(rx) > 0.2f || std::abs(ry) > 0.2f;
  static uint64_t logged = 0;
  if (active && now - logged > 1000) {
    logged = now;
    REXLOG_INFO("camera: right stick ({:.2f} {:.2f}) look yaw {:.2f} pitch {:.2f}", rx, ry, g_look_yaw, g_look_pitch);
  }
  if (active) {
    g_look_yaw += rx * 2.4f * dt;
    g_look_pitch = std::fmax(-0.6f, std::fmin(0.8f, g_look_pitch + ry * 1.6f * dt));
  } else {
    const float k = std::exp(-dt * 2.5f);
    g_look_yaw *= k;
    g_look_pitch *= k;
  }
}

// Camera mode on an attached view (game camera, behind, first person, the fixed views): the
// sticks move the camera relative to what it follows - right / up / forward in the view's own
// frame, and turned. Each view keeps its own, and it stays after camera mode is left.
struct Adjust {
  float right = 0, up = 0, fwd = 0, yaw = 0, pitch = 0;
  bool Any() const { return right != 0 || up != 0 || fwd != 0 || yaw != 0 || pitch != 0; }
};
Adjust g_adj[6][16];   // g_lock: [mode][fixed view, for kView]
Adjust& CurrentAdjust() {
  const int mode = g_mode.load();
  return g_adj[mode >= 0 && mode < 6 ? mode : 0][mode == kView ? (g_view & 15) : 0];
}
bool Adjustable(int mode) { return mode == kGame || mode == kFirst || mode == kBehind || mode == kView; }
// What is shown: the view's own camera with its offset.
Cam Shown() {
  Cam c = g_free;
  const int mode = g_mode.load();
  if (!Adjustable(mode)) return c;
  const Adjust& a = CurrentAdjust();
  if (!a.Any()) return c;
  const float fx = std::sin(c.yaw), fz = std::cos(c.yaw);   // forward, level
  const float rx = -fz, rz = fx;                              // right, as in the free camera
  c.eye[0] += rx * a.right + fx * a.fwd;
  c.eye[1] += a.up;
  c.eye[2] += rz * a.right + fz * a.fwd;
  c.yaw += a.yaw;
  c.pitch = std::fmax(-1.55f, std::fmin(1.4f, c.pitch + a.pitch));
  return c;
}

void FollowPlayer(uint8_t* base) {   // with g_lock held, on the render thread
  const int mode = g_mode.load();
  if (mode != kFirst && mode != kBehind) {
    ShowHead(base);
    g_have_hips = false;
    return;
  }
  static uint64_t traced = 0;
  const bool trace = NbaNowMs() - traced > 1000;
  if (trace) traced = NbaNowMs();
  if (g_bodies.empty()) {
    if (trace) REXLOG_INFO("camera follow: no bodies");
    return;
  }
  const int which = g_follow < 0 ? g_auto : std::min(g_follow, int(g_bodies.size()) - 1);
  const uint32_t obj = g_bodies[size_t(which)];
  FindHips(base);
  if (!g_hips) {
    if (trace) REXLOG_INFO("camera follow: positions not found yet");
    return;
  }
  if (!obj || !Readable(base + obj + g_hips, 32)) {
    if (trace) REXLOG_INFO("camera follow: player 0x{:08X} not readable", obj);
    return;
  }
  float hips[3], chest[3];
  for (int i = 0; i < 3; ++i) {
    hips[i] = GetF(base + obj + g_hips + 4 * i);
    chest[i] = GetF(base + obj + g_hips + 16 + 4 * i);
  }
  if (trace) {
    std::string names;
    for (const auto& [n, o] : g_players) names += " " + n + "@" + std::to_string(o);
    REXLOG_INFO("camera follow: {} players:{} | following body {} ({}) 0x{:08X} hips ({:.2f} {:.2f} {:.2f})",
                g_players.size(), names, which, BodyName(which), obj, hips[0], hips[1], hips[2]);
  }
  if (!(hips[1] > 0.5f && hips[1] < 60.0f)) return;
  NbaLivePose pose;
  bool have_pose = false;
  {
    std::vector<uint32_t> named;
    for (const auto& pr : g_players) named.push_back(pr.second);
    have_pose = NbaLivePoseNear(named, hips[0], hips[1], hips[2], 3.0f, &pose);
  }
  if (trace) {
    if (have_pose)
      REXLOG_INFO("camera follow: skeleton of 0x{:08X}: facing ({:.2f} {:.2f}) head ({:.2f} {:.2f} {:.2f})",
                  pose.player, pose.facing[0], pose.facing[1], pose.head[0], pose.head[1], pose.head[2]);
    else
      REXLOG_INFO("camera follow: no live skeleton near the hips");
  }
  // facing: where the player is going, measured every 100 ms; standing still, keep the last
  // direction. The lean (hips -> chest; players stand bent forward) is only used until the
  // player has moved: ball handlers lean back, so it points the wrong way with the ball.
  {
    static uint32_t face_obj = 0;
    static bool face_known = false;
    static uint64_t sampled = 0;
    static float from[3] = {0, 0, 0};
    const uint64_t now = NbaNowMs();
    if (obj != face_obj) {           // another player: start over
      face_obj = obj;
      face_known = false;
      sampled = now;
      std::memcpy(from, hips, sizeof(from));
    }
    float tx = 0, tz = 0;
    float px = 0, pz = 0;
    // the live skeleton (src/live_pose.cpp): the hips' facing, exactly as drawn this frame
    bool from_pose = have_pose && (pose.facing[0] != 0 || pose.facing[1] != 0);
    if (from_pose) {
      px = pose.facing[0];
      pz = pose.facing[1];
    } else {
      from_pose = NbaBodyFacing(hips[0], hips[2], &px, &pz);
    }
    if (from_pose) {   // the pose knows: no guessing
      tx = px;
      tz = pz;
      face_known = true;
    } else if (now - sampled >= 100) {
      const float dt = float(now - sampled) / 1000.0f;
      const float vx = (hips[0] - from[0]) / dt, vz = (hips[2] - from[2]) / dt;
      const float speed = std::sqrt(vx * vx + vz * vz);   // court units a second
      if (speed > 4.0f && speed < 80.0f) {
        tx = vx / speed;
        tz = vz / speed;
        face_known = true;
      }
      sampled = now;
      std::memcpy(from, hips, sizeof(from));
    }
    if (!face_known && tx == 0 && tz == 0) {
      const float lx = hips[0] - chest[0], lz = hips[2] - chest[2];   // +0x850 sits behind: face away from it
      const float lean = std::sqrt(lx * lx + lz * lz);
      if (lean > 0.12f) {
        tx = lx / lean;
        tz = lz / lean;
      }
    }
    if (tx != 0 || tz != 0) {
      const float k = from_pose ? 0.06f : 0.3f;   // the pose: every pass; travel: every 100 ms
      g_face[0] += (tx - g_face[0]) * k;
      g_face[1] += (tz - g_face[1]) * k;
      const float fn = std::sqrt(g_face[0] * g_face[0] + g_face[1] * g_face[1]) + 1e-6f;
      g_face[0] /= fn;
      g_face[1] /= fn;
    }
  }
  std::memcpy(g_last_hips, hips, sizeof(hips));
  g_have_hips = true;
  Cam c;
  c.yaw = std::atan2(g_face[0], g_face[1]);
  // the right stick turns the view round the player (behind) or the head (first person)
  const float ly = g_look_yaw, cy = std::cos(ly), sy = std::sin(ly);
  const float dx = g_face[0] * cy + g_face[1] * sy, dz = -g_face[0] * sy + g_face[1] * cy;
  const float rx = -dz, rz = dx;   // the player's right as we look
  c.yaw = std::atan2(dx, dz);
  if (mode == kFirst && g_fp_eyes && have_pose) {
    // from the real head: the Head joint is the base of the skull, eyes ~0.9 up it. Still a
    // little ahead of the face: the head is a picture card turned to the camera, so from inside
    // it the player's own face would fill the view. Head nods tilt the view (damped).
    static float eye[3] = {0, 0, 0}, nod = 0;
    static uint32_t eye_of = 0;
    float target[3];
    for (int k = 0; k < 3; ++k) target[k] = pose.head[k] + pose.head_up[k] * 0.9f;
    target[0] += dx * 1.6f;
    target[2] += dz * 1.6f;
    const float k = pose.player == eye_of ? 0.5f : 1.0f;   // smooth out animation jitter
    eye_of = pose.player;
    for (int i = 0; i < 3; ++i) eye[i] += (target[i] - eye[i]) * k;
    nod += (std::fmax(-0.5f, std::fmin(0.5f, pose.head_fwd[1])) - nod) * 0.2f;
    std::memcpy(c.eye, eye, sizeof(eye));
    c.pitch = -0.08f + 0.5f * nod + g_look_pitch;
  } else if (mode == kFirst && g_fp_eyes) {
    // no skeleton (yet): ahead of where the head usually is
    c.eye[0] = hips[0] + dx * 2.2f;
    c.eye[1] = hips[1] + 8.0f;
    c.eye[2] = hips[2] + dz * 2.2f;
    c.pitch = -0.08f + g_look_pitch;
  } else if (mode == kFirst) {   // close, just behind the right shoulder: you see yourself and the ball
    c.eye[0] = hips[0] - dx * 7.0f + rx * 2.5f;
    c.eye[1] = hips[1] + 5.5f - g_look_pitch * 3.0f;
    c.eye[2] = hips[2] - dz * 7.0f + rz * 2.5f;
    c.pitch = -0.12f + g_look_pitch;
  } else {
    c.eye[0] = hips[0] - dx * 16.0f;
    c.eye[1] = hips[1] + 9.0f - g_look_pitch * 10.0f;
    c.eye[2] = hips[2] - dz * 16.0f;
    c.pitch = -0.22f + g_look_pitch;
    ShowHead(base);
    // NBAJAM_CAMERA_TOP=1 (tests): straight down onto the followed position instead, so the
    // player at the centre of the picture is the one that position belongs to
    // NBAJAM_CAMERA_FEET=1 (tests): side-on and low, looking at the followed player's feet
    static const bool feet = NbaEnvOn("NBAJAM_CAMERA_FEET");
    if (feet) {
      const float sx = -g_face[1], sz = g_face[0];   // the player's side
      c.eye[0] = hips[0] + sx * 9.0f;
      c.eye[1] = 1.6f;
      c.eye[2] = hips[2] + sz * 9.0f;
      c.yaw = std::atan2(-sx, -sz);
      c.pitch = -0.02f;
    }
    // NBAJAM_CAMERA_SIDE=1 (tests): side-on at the player's height, close
    static const bool side = NbaEnvOn("NBAJAM_CAMERA_SIDE");
    if (side) {
      const float sx = -g_face[1], sz = g_face[0];
      c.eye[0] = hips[0] + sx * 7.0f;
      c.eye[1] = hips[1] + 0.5f;
      c.eye[2] = hips[2] + sz * 7.0f;
      c.yaw = std::atan2(-sx, -sz);
      c.pitch = -0.05f;
    }
    static const bool top = NbaEnvOn("NBAJAM_CAMERA_TOP");
    if (top) {
      c.eye[0] = hips[0];
      c.eye[1] = hips[1] + 30.0f;
      c.eye[2] = hips[2];
      c.yaw = 0.0f;
      c.pitch = -1.5f;
    }
  }
  g_free = c;
}

// ------------------------------------------------------------------ set views and the dunk cam
// The court (measured): long axis x, hoops at x = +-39.9, z = 0, rims 13.4 up; floor y = 0;
// baselines about x = +-47, sidelines z = +-25. Players' hips stand about 4.4 up.
constexpr float kHoopX = 39.9f, kRimY = 13.4f;

Cam LookAt(float ex, float ey, float ez, float tx, float ty, float tz) {
  Cam c;
  c.eye[0] = ex; c.eye[1] = ey; c.eye[2] = ez;
  const float dx = tx - ex, dy = ty - ey, dz = tz - ez;
  c.yaw = std::atan2(dx, dz);
  c.pitch = std::fmax(-1.55f, std::atan2(dy, std::sqrt(dx * dx + dz * dz)));
  return c;
}

bool BodyHips(uint8_t* base, int i, float out[3]) {   // with g_lock held
  if (i < 0 || i >= int(g_bodies.size()) || !g_hips || !Readable(base + g_bodies[size_t(i)] + g_hips, 12)) return false;
  for (int k = 0; k < 3; ++k) out[k] = GetF(base + g_bodies[size_t(i)] + g_hips + 4 * k);
  return out[1] > 0.3f && out[1] < 60.0f;
}

const char* const kViews[] = {
    "Rim, left end", "Rim, right end", "Top down, whole court", "Overhead on your player",
    "High sideline", "High sideline, far side",
    "Isometric, near left", "Isometric, near right", "Isometric, far left", "Isometric, far right",
    "Baseline, left end", "Baseline, right end",
};
constexpr int kViewCount = int(sizeof(kViews) / sizeof(kViews[0]));

Cam ViewCam(uint8_t* base, int view) {   // with g_lock held
  float p1[3] = {0, 4.4f, 0};
  const bool have = BodyHips(base, g_follow < 0 ? g_auto : g_follow, p1);
  switch (view) {
    case 0:     // just over a rim looking down at the court, wide (set up by eye in the free camera:
    case 1: {   // eye 40.3 15.8 -0.3, yaw -89, pitch -31, 110 degrees; mirrored for the other end)
      const float sx = view == 0 ? -1.0f : 1.0f;
      Cam c;
      c.eye[0] = sx * 40.3f; c.eye[1] = 15.8f; c.eye[2] = -0.3f * sx;
      c.yaw = -sx * 89.0f / 57.2958f;
      c.pitch = -31.0f / 57.2958f;
      return c;
    }
    case 2: return LookAt(0.0f, 92.0f, 0.01f, 0.0f, 0.0f, 0.0f);
    case 3: return have ? LookAt(p1[0], p1[1] + 38.0f, p1[2] + 0.01f, p1[0], 0.0f, p1[2]) : LookAt(0, 92, 0.01f, 0, 0, 0);
    case 4: return LookAt(0.0f, 48.0f, 78.0f, 0.0f, 0.0f, 0.0f);
    case 5: return LookAt(0.0f, 48.0f, -78.0f, 0.0f, 0.0f, 0.0f);
    case 6: return LookAt(-62.0f, 52.0f, 58.0f, 0.0f, 0.0f, 0.0f);
    case 7: return LookAt(62.0f, 52.0f, 58.0f, 0.0f, 0.0f, 0.0f);
    case 8: return LookAt(-62.0f, 52.0f, -58.0f, 0.0f, 0.0f, 0.0f);
    case 9: return LookAt(62.0f, 52.0f, -58.0f, 0.0f, 0.0f, 0.0f);
    case 10: return LookAt(-80.0f, 44.0f, 0.0f, 0.0f, 0.0f, 0.0f);   // high enough to see over the backboard
    default: return LookAt(80.0f, 44.0f, 0.0f, 0.0f, 0.0f, 0.0f);
  }
}

float Smooth(float t) { t = std::fmax(0.0f, std::fmin(1.0f, t)); return t * t * (3.0f - 2.0f * t); }

Cam Blend(const Cam& a, const Cam& b, float t) {
  Cam c;
  for (int i = 0; i < 3; ++i) c.eye[i] = a.eye[i] + (b.eye[i] - a.eye[i]) * t;
  float dy = b.yaw - a.yaw;
  while (dy > 3.14159265f) dy -= 6.2831853f;
  while (dy < -3.14159265f) dy += 6.2831853f;
  c.yaw = a.yaw + dy * t;
  c.pitch = a.pitch + (b.pitch - a.pitch) * t;
  return c;
}

// A glide of the free camera (the demo's fly-through): from where it is to `to` over a time.
struct Glide {
  bool on = false;
  Cam from, to;
  uint64_t t0 = 0;
  float secs = 1;
} g_glide;   // g_lock
void GlideStep() {   // with g_lock held, every pass
  if (!g_glide.on || g_mode.load() != kFree) return;
  float t = float(NbaNowMs() - g_glide.t0) / 1000.0f / g_glide.secs;
  if (t >= 1.0f) { t = 1.0f; g_glide.on = false; }
  t = t * t * (3.0f - 2.0f * t);   // ease in and out
  g_free = Blend(g_glide.from, g_glide.to, t);
}

// The dunk cam: when a player is high in the air near a hoop, circle them at their height, then
// glide back to the view you had once they're down.
bool g_dunk_cam = false;    // g_lock
const char* const kDunkStyleNames[kDunkStyles] = {"circle round", "side, close", "from behind", "from the rim",
                                                  "dunker's eyes"};
bool g_stick_follow = true; // g_lock: the left stick follows our camera
std::atomic<bool> g_vibration{true};   // controller rumble on

// Paused (pause menu, timeouts, half time...): every player stands perfectly still, while in
// play someone always moves, if only an idle sway. Then the game's camera shows its menus.
bool g_paused = false;      // g_lock
void CheckPaused(uint8_t* base) {   // with g_lock held, every pass
  static float last[8][3];
  static uint64_t still_since = 0;
  const uint64_t now = NbaNowMs();
  bool same = !g_bodies.empty() && g_hips;
  for (size_t i = 0; i < g_bodies.size() && i < 8; ++i) {
    float h[3];
    if (!BodyHips(base, int(i), h)) { same = false; continue; }
    if (std::memcmp(h, last[i], sizeof(h)) != 0) same = false;
    std::memcpy(last[i], h, sizeof(h));
  }
  if (!same) still_since = now;
  const bool paused = same && now - still_since > 400;
  if (paused != g_paused) {
    g_paused = paused;
    REXLOG_INFO("camera: {}", paused ? "paused - the game's camera for the menu" : "playing - our camera again");
    if (paused && g_mode.load() != kGame && !g_cam_mode) { g_have_written = false; g_give_back = true; }
  }
}
struct Dunk {
  int phase = 0;            // 0 idle, 1 orbiting, 2 returning
  int body = -1;
  int prev = kGame;
  uint64_t t0 = 0, landed = 0, back0 = 0;
  float angle0 = 0;
  float dir[2] = {1, 0};    // the way to the hoop on the floor, fixed when the dunk starts
  float side = 1;           // which hoop (+-1)
  Cam from, last;
} g_dk;
constexpr float kDunkOrbit = 6.2831853f / 1.8f;   // one turn in 1.8 s

// Who is dunking: whoever the game is playing a dunk animation on (src/anim_probe.cpp - the
// clip's skeleton, matched to a body by its hips), near a rim. An alley-oop's man only once the
// ball is in his hands (its draw, src/draw_hook.cpp): his leap starts before the pass. Not a guess
// from heights any more, so not a jumper by the rim either.
float g_dunk_why[3];   // the last pick: kind (1 dunk, 2 alley-oop), distance to the rim, whether matched by skeleton
const char* g_dunk_clip = "";
std::atomic<uint32_t> g_dunk_cam_count{0};
int DunkerNow(uint8_t* base) {   // with g_lock held
  uint32_t skel = 0;
  int kind = 0;
  const char* name = "";
  // a dunk: as it starts. An alley-oop: for a while after, as its clip starts with the jump,
  // before the ball arrives (the catcher has to have it, below)
  if (!NbaDunkClipPlaying(2000, &skel, &kind, &name)) return -1;
  if (kind != 2 && !NbaDunkClipPlaying(150, nullptr, nullptr, nullptr)) return -1;
  float sh[3];
  bool have_sh = false;
  if (skel) {
    static NbaLiveSkeleton sk;
    if (NbaLiveNewestPose(skel, &sk) && sk.joints > 0) {
      std::memcpy(sh, sk.p[0], sizeof(sh));
      have_sh = true;
    }
  }
  float ball[3];
  const bool have_ball = NbaBallPosition(ball);
  int best = -1;
  float best_score = -1e9f;
  std::string why;   // each body's distances, for the log when an alley-oop finds no catcher
  for (int i = 0; i < int(g_bodies.size()); ++i) {
    float h[3];
    if (!BodyHips(base, i, h)) continue;
    const float dx = std::abs(h[0]) - kHoopX, dz = h[2], d = std::sqrt(dx * dx + dz * dz);
    if (kind == 2) {
      char one[64];
      const float bd = have_ball ? std::sqrt((ball[0] - h[0]) * (ball[0] - h[0]) + (ball[1] - h[1]) * (ball[1] - h[1]) +
                                             (ball[2] - h[2]) * (ball[2] - h[2])) : -1.0f;
      std::snprintf(one, sizeof(one), " [%d: rim %.1f ft, ball %.1f ft, hips up %.1f]", i, d, bd, h[1]);
      why += one;
    }
    if (d > 24.0f) continue;
    float score = -d;
    if (have_sh) {   // the clip's own player
      const float ex = h[0] - sh[0], ey = h[1] - sh[1], ez = h[2] - sh[2];
      const float e2 = ex * ex + ey * ey + ez * ez;
      if (e2 > 3.0f * 3.0f) continue;
      score = -e2;
    }
    if (kind == 2) {
      // an alley-oop: the catcher is the one high in the air near the rim, while the ball is
      // still on its way (not the passer, who may jump to pass, still holding it away out)
      if (h[1] < 9.0f || d > 18.0f) continue;
      if (have_ball && d > 8.0f) {
        const float bx = ball[0] - h[0], by = ball[1] - h[1], bz = ball[2] - h[2];
        if (bx * bx + by * by + bz * bz < 6.0f * 6.0f) continue;
      }
      score = h[1];   // the highest
    } else if (!have_sh) {   // a dunk whose dunker is unknown: he has the ball
      if (!have_ball) continue;
      const float bx = ball[0] - h[0], by = ball[1] - h[1], bz = ball[2] - h[2];
      if (bx * bx + by * by + bz * bz > 6.0f * 6.0f) continue;
    }
    if (score > best_score) {
      best_score = score;
      best = i;
      g_dunk_why[0] = float(kind);
      g_dunk_why[1] = d;
      g_dunk_why[2] = have_sh ? 1.0f : 0.0f;
      g_dunk_clip = name;
    }
  }
  if (best < 0 && kind == 2) {   // a few times a second at most
    static uint64_t said = 0;
    if (NbaNowMs() - said > 300) {
      said = NbaNowMs();
      REXLOG_INFO("camera: alley-oop {} - no catcher yet:{}", name, why);
    }
  }
  return best;
}

void DunkCam(uint8_t* base) {   // with g_lock held, every pass
  static const bool env = NbaEnvOn("NBAJAM_CAMERA_DUNK");
  if (env) g_dunk_cam = true;
  // NBAJAM_CAMERA_DUNK_STYLE=n (tests): which style, as numbered in kDunkStyleNames
  static const int env_style = NbaEnv("NBAJAM_CAMERA_DUNK_STYLE").empty() ? -1 : std::atoi(NbaEnv("NBAJAM_CAMERA_DUNK_STYLE").c_str());
  if (env_style >= 0 && env_style < kDunkStyles) g_dunk_style = env_style;
  const uint64_t now = NbaNowMs();
  const int mode = g_mode.load();
  if (g_dk.phase == 0) {
    if (!g_dunk_cam || !g_have_game || g_paused || mode == kFree) return;
    if (g_dk.t0 && now - g_dk.t0 < 3000) return;   // the same dunk's animation still running on
    const int i = DunkerNow(base);
    float h[3];
    if (i >= 0 && BodyHips(base, i, h)) {
      {
        g_dk.phase = 1;
        g_dunk_cam_count.fetch_add(1);
        g_dk.body = i;
        g_dk.prev = mode;
        g_dk.t0 = now;
        g_dk.landed = 0;
        g_dk.from = mode == kGame ? Cam::FromView(g_game) : g_free;
        // start the circle where the camera already is, seen from the player
        g_dk.angle0 = std::atan2(g_dk.from.eye[0] - h[0], g_dk.from.eye[2] - h[2]);
        // the approach: fixed now - near the rim the line to it is too short to steer by
        g_dk.side = h[0] < 0 ? -1.0f : 1.0f;
        float ax = g_dk.side * kHoopX - h[0], az = -h[2];
        float an = std::sqrt(ax * ax + az * az);
        if (an < 2.0f) {   // already under it: towards the court
          ax = -g_dk.side;
          az = 0;
          an = 1;
        }
        g_dk.dir[0] = ax / an;
        g_dk.dir[1] = az / an;
        g_mode = kDunk;
        REXLOG_INFO("camera: dunk cam on player {} at ({:.1f} {:.1f} {:.1f}), {} {} from {:.1f} ft{}", i + 1, h[0], h[1],
                    h[2], g_dunk_why[0] > 1.5f ? "alley-oop" : "dunk", g_dunk_clip, g_dunk_why[1],
                    g_dunk_why[2] > 0 ? "" : " (whose by the ball)");
      }
    }
    return;
  }
  if (g_dk.phase == 1 && mode != kDunk) {   // the panel changed the mode: stop
    g_dk.phase = 0;
    return;
  }
  if (g_dk.phase != 1) return;
  // for the first half second, keep picking: a defender can leave the floor first
  if (now - g_dk.t0 < 500) {
    const int i = DunkerNow(base);
    if (i >= 0) g_dk.body = i;
  }
  float h[3];
  const bool ok = BodyHips(base, g_dk.body, h);
  if (ok) {
    const float t = float(now - g_dk.t0) / 1000.0f;
    // the hoop being attacked, and which way it is from the player
    const float sx = g_dk.side, hx = g_dk.dir[0], hz = g_dk.dir[1];
    // the dunker's real head (src/live_pose.cpp): flips and spins put it anywhere round the hips
    NbaLivePose pose;
    std::vector<uint32_t> named;
    for (const auto& pr : g_players) named.push_back(pr.second);
    const bool have_pose = NbaLivePoseNear(named, h[0], h[1], h[2], 3.0f, &pose);
    float head[3] = {h[0], h[1] + 1.5f, h[2]};
    if (have_pose) std::memcpy(head, pose.head, sizeof(head));
    Cam styled;
    bool use_styled = true;
    switch (g_dunk_style) {
      case kDunkSide:   // close, square on to the line to the hoop, at the player's height
        // far enough back for the dunker and the rim both (the lens is 60 degrees across)
        styled = LookAt(h[0] - hz * 22.0f + hx * 3.0f, h[1] + 2.5f, h[2] + hx * 22.0f + hz * 3.0f,
                        (head[0] + sx * kHoopX) * 0.5f, (head[1] + kRimY) * 0.5f, head[2] * 0.5f);   // between head and rim
        break;
      case kDunkRear:   // behind and a little above, looking past the player at the rim
        styled = LookAt(h[0] - hx * 20.0f, h[1] + 5.0f, h[2] - hz * 20.0f, sx * kHoopX, kRimY, 0.0f);
        break;
      case kDunkRim:    // from just behind and above the rim, still, straight down the court through a wide
        // lens (100 degrees): the dunker flies into a steady shot from wherever he takes off
        styled = LookAt(sx * (kHoopX + 1.5f), kRimY + 4.0f, 0.0f, sx * (kHoopX - 14.0f), 4.0f, 0.0f);
        break;
      case kDunkEyes: {   // riding along: from the top of the head (smoothed), always on the rim
        // the head's own turn isn't followed - through a 720 that's no way to watch a dunk
        static float eye[3];
        float target[3] = {head[0], head[1] + 1.0f, head[2]};
        if (have_pose)
          for (int k = 0; k < 3; ++k) target[k] = head[k] + pose.head_up[k] * 1.0f;
        // and out in front of the face towards the rim, or the view is the inside of the head
        // (a picture card, plus the headband)
        {
          float rx = sx * kHoopX - target[0], ry = kRimY - target[1], rz = -target[2];
          const float rn = std::sqrt(rx * rx + ry * ry + rz * rz);
          const float ahead = std::fmin(1.4f, rn * 0.5f);
          if (rn > 1e-3f) {
            target[0] += rx / rn * ahead;
            target[1] += ry / rn * ahead;
            target[2] += rz / rn * ahead;
          }
        }
        // once the head drops below the rim (the dunk done) the eye stays up there, looking at
        // the rim: following the dunker down only shows the back of their head
        static uint64_t held_for = 0;
        if (t > 0.2f && head[1] < kRimY - 0.5f) held_for = g_dk.t0;
        if (held_for != g_dk.t0) {
          // not smoothed: a dunker flies at the rim fast enough that any lag puts the eye
          // behind their own back
          for (int i = 0; i < 3; ++i) eye[i] = target[i];
        }
        styled = LookAt(eye[0], eye[1], eye[2], sx * kHoopX, kRimY - 0.5f, 0.0f);
        // within a couple of units of the rim the rim fills the view: rise and look down through it
        const float rx = sx * kHoopX - eye[0], rz = -eye[2];
        if (rx * rx + rz * rz < 9.0f) styled.pitch = std::fmin(styled.pitch, -0.9f);
        break;
      }
      default:
        use_styled = false;
    }
    const float a = g_dk.angle0 + kDunkOrbit * t;
    // a full circle; where it passes behind the hoop (backboard, its support) it rises over them
    const float ex = h[0] + 20.0f * std::sin(a), ez = h[2] + 20.0f * std::cos(a);
    float ey = h[1] + 3.0f;
    const float behind = std::fmax(0.0f, std::fmin(1.0f, (std::abs(ex) - (kHoopX - 5.0f)) / 4.0f)) *
                         std::fmax(0.0f, std::fmin(1.0f, (9.0f - std::abs(ez)) / 4.0f));
    if (ey < 23.0f) ey += (23.0f - ey) * behind;
    const Cam orbit = use_styled ? styled : LookAt(ex, ey, ez, head[0], head[1], head[2]);
    // in fast: a dunk is under a second, the flight there was eating half of it
    g_dk.last = Blend(g_dk.from, orbit, Smooth(t / 0.12f));
    g_free = g_dk.last;
    // tests: a picture mid-flight (NBAJAM_CAPTURE_AFTER_MS=event:N)
    static uint64_t pictured = 0;
    if (t > 0.3f && pictured != g_dk.t0) {
      pictured = g_dk.t0;
      NbaRenderCaptureEvent();
    }
    static uint64_t logged = 0;
    if (now - logged >= 150) {
      logged = now;
      REXLOG_INFO("camera: dunk t {:.2f} hips ({:.1f} {:.1f} {:.1f}) head ({:.1f} {:.1f} {:.1f}){} eye ({:.1f} {:.1f} {:.1f}) "
                  "yaw {:.2f} pitch {:.2f}", t, h[0], h[1], h[2], head[0], head[1], head[2], have_pose ? "" : " (guessed)",
                  g_free.eye[0], g_free.eye[1], g_free.eye[2], g_free.yaw, g_free.pitch);
    }
    if (h[1] < 6.5f) { if (!g_dk.landed) g_dk.landed = now; } else g_dk.landed = 0;
  }
  if (!ok || (g_dk.landed && now - g_dk.landed > 650) || now - g_dk.t0 > 5000) {   // (the finish held a moment)
    g_dk.phase = 2;
    g_dk.back0 = now;
    if (g_dk.prev != kGame) g_mode = g_dk.prev;   // its own camera runs again; blended in DunkReturn
  }
}

void DunkReturn() {   // with g_lock held, after the mode's own camera has set g_free
  if (g_dk.phase != 2) return;
  const float t = Smooth(float(NbaNowMs() - g_dk.back0) / 700.0f);
  Cam target = g_free;
  if (g_dk.prev == kGame) {
    View v;
    v.Load(g_enter[0]);   // the game's camera as it was when the dunk cam took over
    target = g_entered && v.Plausible() ? Cam::FromView(v) : Cam::FromView(g_game);
  }
  g_free = Blend(g_dk.last, target, t);
  if (t >= 1.0f) {
    g_dk.phase = 0;
    if (g_dk.prev == kGame) {
      g_mode = kGame;
      g_have_written = false;
      g_give_back = true;
    }
  }
}

// On the game's own camera the right stick swings it round the spot it looks at (where its line
// of sight meets the players' height), and lets go back to the game once the stick is released.
bool g_orbiting = false;   // g_lock
void GameOrbit() {   // with g_lock held, every pass
  const bool want = g_mode.load() == kGame && g_have_game && (!g_paused || g_cam_mode) &&
                    (std::abs(g_look_yaw) > 0.01f || std::abs(g_look_pitch) > 0.01f ||
                     g_cam_mode || g_adj[kGame][0].Any());
  if (!want) {
    if (g_orbiting) { g_orbiting = false; g_have_written = false; g_give_back = true; }
    return;
  }
  g_orbiting = true;
  const Cam gc = Cam::FromView(g_game);
  float f[3];
  gc.Forward(f);
  const float t = f[1] < -0.05f ? (gc.eye[1] - 4.0f) / -f[1] : 60.0f;
  const float tx = gc.eye[0] + f[0] * t, ty = gc.eye[1] + f[1] * t, tz = gc.eye[2] + f[2] * t;
  const float ox = gc.eye[0] - tx, oz = gc.eye[2] - tz;
  const float cy = std::cos(g_look_yaw), sy = std::sin(g_look_yaw);
  const float rx = ox * cy - oz * sy, rz = ox * sy + oz * cy;
  const float dist = std::sqrt(rx * rx + rz * rz);
  const float h = gc.eye[1] - ty;
  const float ang = std::atan2(h, dist) - g_look_pitch;   // stick up looks up: the camera drops
  const float r = std::sqrt(dist * dist + h * h);
  const float nd = r * std::cos(std::fmax(0.05f, std::fmin(1.45f, ang)));
  const float nh = r * std::sin(std::fmax(0.05f, std::fmin(1.45f, ang)));
  g_free = LookAt(tx + rx / (dist + 1e-4f) * nd, ty + nh, tz + rz / (dist + 1e-4f) * nd, tx, ty, tz);
}

void ViewCamera(uint8_t* base) {   // with g_lock held
  if (g_mode.load() != kView) return;
  g_free = ViewCam(base, g_view);
  g_free.yaw += g_look_yaw;   // the right stick looks around
  g_free.pitch = std::fmax(-1.55f, std::fmin(1.2f, g_free.pitch + g_look_pitch));
}

bool Near(const float a[3], const float b[3], float tol) {
  return std::abs(a[0] - b[0]) < tol && std::abs(a[1] - b[1]) < tol && std::abs(a[2] - b[2]) < tol;
}

// NBAJAM_CAMERA_SHOTS="ms:dx,dy,dz,dyaw,dpitch;ms:off;..." - for unattended tests: at each
// time (ms after start) switch to the free camera, placed at the game camera's position moved
// by (dx, dy, dz) and turned by dyaw / dpitch degrees; "off" hands back to the game camera.
const uint64_t g_start = NbaNowMs();

struct Shot {
  uint64_t at;
  bool off;
  float d[6];    // dx dy dz dyaw dpitch [field of view in degrees, 0 = the game's]
  int follow = 0;  // kFirst / kBehind: d[0] is the player's number
};

std::vector<Shot> ParseShots() {
  std::vector<Shot> out;
  const std::string text = NbaEnv("NBAJAM_CAMERA_SHOTS");
  size_t at = 0;
  while (at < text.size()) {
    size_t end = text.find(';', at);
    if (end == std::string::npos) end = text.size();
    const std::string item = text.substr(at, end - at);
    at = end + 1;
    const size_t colon = item.find(':');
    if (colon == std::string::npos) continue;
    Shot s{std::strtoull(item.c_str(), nullptr, 10), false, {0, 0, 0, 0, 0, 0}, 0};
    const std::string rest = item.substr(colon + 1);
    if (rest == "off") {
      s.off = true;
    } else if (rest.rfind("view:", 0) == 0) {
      s.follow = kView;
      s.d[0] = float(std::atoi(rest.c_str() + 5));
    } else if (rest.rfind("fp:", 0) == 0 || rest.rfind("behind:", 0) == 0) {
      s.follow = rest[0] == 'f' ? kFirst : kBehind;
      s.d[0] = float(std::atoi(rest.c_str() + rest.find(':') + 1));
    } else {
      std::sscanf(rest.c_str(), "%f,%f,%f,%f,%f,%f", &s.d[0], &s.d[1], &s.d[2], &s.d[3], &s.d[4], &s.d[5]);
    }
    out.push_back(s);
  }
  return out;
}

const std::string& LogMode() {
  static const std::string mode = NbaEnv("NBAJAM_CAMERA");
  return mode;
}

void Log(uint32_t renderer, const View& v) {
  static std::mutex lock;
  static std::unordered_map<uint32_t, uint32_t> calls;
  static auto last = std::chrono::steady_clock::now();
  std::lock_guard<std::mutex> g(lock);
  ++calls[renderer];
  const auto now = std::chrono::steady_clock::now();
  if (now - last < std::chrono::seconds(2)) return;
  last = now;
  float e[3];
  v.Eye(e);
  std::string list;
  for (const auto& [r, n] : calls) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), " 0x%08X:%u", r, n);
    list += buf;
  }
  REXLOG_INFO("camera: renderers (calls in 2 s):{} | this one 0x{:08X} eye ({:.2f}, {:.2f}, {:.2f})", list,
              renderer, e[0], e[1], e[2]);
  calls.clear();
}

}  // namespace

void NbaCameraPass(PPCRegister& r28, PPCRegister& r30) {
  (void)r28;
  uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
  const uint32_t renderer = r30.u32;
  uint8_t* p = base + renderer + 656;
  if (!renderer || !Readable(p, 64)) return;
  View v;
  v.Load(p);
  if (!v.Plausible()) return;
  if (LogMode() == "log") Log(renderer, v);

  float e[3];
  v.Eye(e);
  // The gameplay camera: high above the floor, no roll (its right axis stays level).
  bool ours_back = false;
  {
    std::lock_guard<std::mutex> g(g_lock);
    if (g_have_written) {
      float w[3];
      g_written.Eye(w);
      ours_back = Near(e, w, 1e-3f) && std::abs(v.R(2, 2) - g_written.R(2, 2)) < 1e-5f &&
                  std::abs(v.R(0, 2) - g_written.R(0, 2)) < 1e-5f;
    }
    ours_back = ours_back || OursRecently(v);
  }
  // The gameplay camera: high above the floor, no roll (its right axis stays level) - and
  // not our own matrix coming back through the parameters we wrote last frame.
  const bool gameplay = !ours_back && e[1] > 8.0f && std::abs(v.R(1, 0)) < 1e-3f;
  std::lock_guard<std::mutex> g(g_lock);
  if (gameplay) {
    g_game = v;
    g_have_game = true;
    g_game_seen_at = NbaNowMs();
  }
  if (g_have_game) {
    static const std::vector<Shot> shots = ParseShots();
    static size_t next = 0;
    const uint64_t now = NbaNowMs() - g_start;
    while (next < shots.size() && now >= shots[next].at) {
      const Shot& s = shots[next++];
      if (s.follow == kView) {
        g_view = std::max(0, std::min(kViewCount - 1, int(s.d[0])));
        g_mode = kView;
      } else if (s.follow) {
        g_follow = int(s.d[0]);
        g_mode = s.follow;
      } else if (s.off) {
        g_mode = kGame;
        g_have_written = false;
        g_give_back = true;
      } else {
        g_free = Cam::FromView(g_game);
        for (int i = 0; i < 3; ++i) g_free.eye[i] += s.d[i];
        g_free.yaw += s.d[3] / 57.2958f;
        g_free.pitch += s.d[4] / 57.2958f;
        g_fov = s.d[5];
        g_mode = kFree;
      }
      REXLOG_INFO("camera: shot {} at {} ms ({})", next, now,
                  s.follow == kView ? "set view" : s.follow ? (s.follow == kFirst ? "first person" : "behind player")
                           : s.off ? "game camera" : "free camera");
    }
  }
  GiveBack();
  if (!g_bodies.empty()) {
    FindHips(base);
    TrackYours(base);
    // NBAJAM_OBJ_DUMP=path (research): 30 s into the match, the bodies and the named players,
    // 16 KB each, to path (name, address, bytes) - for finding per-player state by diffing runs
    static const std::string dump = NbaEnv("NBAJAM_OBJ_DUMP");
    static uint64_t first = 0;
    static bool dumped = false;
    if (!dump.empty() && !dumped) {
      if (!first) first = NbaNowMs();
      if (NbaNowMs() - first > 30000) {
        dumped = true;
        if (FILE* f = std::fopen(dump.c_str(), "wb")) {
          auto put = [&](const std::string& name, uint32_t obj) {
            if (!Readable(base + obj, 0x4000)) return;
            char head[64]{};
            std::snprintf(head, sizeof(head), "%s", name.c_str());
            std::fwrite(head, 1, 60, f);
            const uint32_t be = __builtin_bswap32(obj);
            std::fwrite(&be, 4, 1, f);
            std::fwrite(base + obj, 1, 0x4000, f);
          };
          for (size_t i = 0; i < g_bodies.size(); ++i) put("body" + std::to_string(i), g_bodies[i]);
          for (const auto& [n, o] : g_players) put(n, o);
          put("hud", kP1Slot & ~0xFFFu);
          std::fclose(f);
          REXLOG_INFO("camera: objects dumped to {} (hud slot byte {}, yours body {})", dump, base[kP1Slot], g_auto);
        }
      }
    }
  }
  CheckPaused(base);
  UpdateLook();
  DunkCam(base);
  GlideStep();
  FollowPlayer(base);
  ViewCamera(base);
  GameOrbit();
  DunkReturn();
  if (LogMode() == "trace") {     // once a second: what the hook sees and decides
    static uint64_t last = 0;
    const uint64_t now = NbaNowMs();
    if (now - last > 1000) {
      last = now;
      float ge[3] = {0, 0, 0}, pe[3] = {0, 0, 0};
      if (g_have_game) g_game.Eye(ge);
      if (Readable(base + kParamTable, 4)) {
        const uint32_t table = GetU(base + kParamTable);
        if (uint8_t* vp = table >= 0x40000000u ? Param(base, table, 0xE0) : nullptr) {
          View pv;
          pv.Load(vp);
          pv.Eye(pe);
        }
      }
      REXLOG_INFO("camera trace: mode {} renderer 0x{:08X} pass eye ({:.1f} {:.1f} {:.1f}) game ({:.1f} {:.1f} {:.1f}) "
                  "view param ({:.1f} {:.1f} {:.1f}) ours_back {} gameplay {} replaced {} entered {}",
                  g_mode.load(), renderer, e[0], e[1], e[2], ge[0], ge[1], ge[2], pe[0], pe[1], pe[2],
                  ours_back, gameplay, g_replaced.load(), g_entered);
    }
  }
  if ((g_mode.load() == kGame && !g_orbiting) || !g_have_game || (g_paused && !g_cam_mode)) return;
  float ge[3];
  g_game.Eye(ge);
  const View ours = Shown().ToView();
  if (Near(e, ge, 0.05f) || ours_back) {
    ours.Store(p);
    g_written = ours;
    g_have_written = true;
    WriteParams(base, ours);
    ++g_replaced;
    return;
  }
  const float mirror[3] = {ge[0], -ge[1], ge[2]};
  if (Near(e, mirror, 0.5f)) {
    (v * g_game.Inverse() * ours).Store(p);
    ++g_mirrored;
  }
}

void NbaCameraPlayers(const std::vector<std::pair<std::string, uint32_t>>& players) {
  bool changed;
  {
    std::lock_guard<std::mutex> g(g_lock);
    changed = players != g_players;
    g_players = players;
    // the bodies may not exist yet when the players do (the selection screen): look again
    static uint64_t retried = 0;
    if (!changed && !players.empty() && g_bodies.size() < players.size() && NbaNowMs() - retried > 3000) {
      retried = NbaNowMs();
      changed = true;
    }
  }
  if (changed) {
    std::vector<uint32_t> named;
    for (const auto& pr : players) named.push_back(pr.second);
    FindBodies(reinterpret_cast<uint8_t*>(NbaGuestBase()), named);
  }
}

// The real pad's left stick and triggers, for flying the free camera while the panel is open
// (the panel only uses the d-pad and face buttons). The most-pushed pad wins.
std::atomic<int> g_fly_x[4], g_fly_y[4], g_fly_lt[4], g_fly_rt[4];


void NbaCameraModeToggle() {
  std::lock_guard<std::mutex> g(g_lock);
  if (!g_cam_mode) {
    const int mode = g_mode.load();
    if (mode == kDunk) { g_mode = g_dk.prev; }   // the dunk cam gives way
    g_dk.phase = 0;
    g_cam_mode = true;
    if (g_cam_pause && !g_paused) g_press_start = 6;
    REXLOG_INFO("camera: camera mode on{}", g_cam_pause ? " (pausing the game)" : "");
  } else {
    g_cam_mode = false;
    if (g_cam_pause && g_paused) g_press_start = 6;   // carry on
    if (g_mode.load() == kGame && !g_adj[kGame][0].Any()) { g_have_written = false; g_give_back = true; }
    REXLOG_INFO("camera: camera mode off");
  }
}
bool NbaCameraModeOn() { return g_cam_mode.load(); }

void NbaCameraResetAll() {
  if (g_cam_mode.load()) NbaCameraModeToggle();   // out of camera mode, the game carried on
  std::lock_guard<std::mutex> g(g_lock);
  if (g_mode.load() != kGame) { g_have_written = false; g_give_back = true; }
  g_mode = kGame;
  g_dk.phase = 0;
  g_view = 0;
  g_fp_eyes = true;
  g_back_dx = kBackDx;
  g_back_dy = kBackDy;
  g_fov = 0.0f;
  g_free = Cam();
  g_dunk_cam = false;
  g_dunk_style = kDunkSide;
  g_stick_follow = true;
  g_vibration = true;
  g_cam_pause = true;
  for (auto& row : g_adj)
    for (Adjust& a : row) a = Adjust();
  g_look_yaw = g_look_pitch = 0.0f;
  REXLOG_INFO("camera: everything reset");
}

void NbaCameraSettings(bool save) {
  std::lock_guard<std::mutex> g(g_lock);
  int mode = g_mode.load();
  if (mode == kDunk) mode = g_dk.prev;
  NbaSettingI(save, "camera.mode", mode);
  if (!save && mode >= kGame && mode <= kView) g_mode = mode;
  NbaSettingI(save, "camera.view", g_view);
  if (g_view < 0 || g_view >= kViewCount) g_view = 0;
  NbaSettingB(save, "camera.first_person_eyes", g_fp_eyes);
  NbaSettingI(save, "camera.follow", g_follow);   // which player first person / behind follow; -1 yours
  if (g_follow < -1 || g_follow > 9) g_follow = -1;
  NbaSettingF(save, "camera.head_back_x", g_back_dx);
  NbaSettingF(save, "camera.head_back_y", g_back_dy);
  g_back_dx = std::clamp(g_back_dx, -0.3f, 0.3f);
  g_back_dy = std::clamp(g_back_dy, -0.3f, 0.3f);
  NbaSettingF(save, "camera.free_fov", g_fov);
  // the free camera's place: only while it's the one in use (the other views move it every frame)
  if (!save || mode == kFree) {
    NbaSettingF(save, "camera.free_x", g_free.eye[0]);
    NbaSettingF(save, "camera.free_y", g_free.eye[1]);
    NbaSettingF(save, "camera.free_z", g_free.eye[2]);
    NbaSettingF(save, "camera.free_yaw", g_free.yaw);
    NbaSettingF(save, "camera.free_pitch", g_free.pitch);
  }
  NbaSettingB(save, "camera.dunk_cam", g_dunk_cam);
  NbaSettingI(save, "camera.dunk_style", g_dunk_style);
  if (g_dunk_style < 0 || g_dunk_style >= kDunkStyles) g_dunk_style = kDunkSide;
  NbaSettingB(save, "camera.controls_follow", g_stick_follow);
  bool vib = g_vibration.load(), cp = g_cam_pause.load();
  NbaSettingB(save, "camera.vibration", vib);
  NbaSettingB(save, "camera.pause_in_camera_mode", cp);
  if (!save) { g_vibration = vib; g_cam_pause = cp; }
  // the camera-mode offsets: only the ones in use are written
  if (save) NbaSettingsErase("camera.offset.");
  for (int m = 0; m < 6; ++m)
    for (int v = 0; v < 16; ++v) {
      Adjust& a = g_adj[m][v];
      if (save && !a.Any()) continue;
      const std::string k = "camera.offset." + std::to_string(m) + "." + std::to_string(v) + ".";
      NbaSettingF(save, k + "right", a.right);
      NbaSettingF(save, k + "up", a.up);
      NbaSettingF(save, k + "forward", a.fwd);
      NbaSettingF(save, k + "yaw", a.yaw);
      NbaSettingF(save, k + "pitch", a.pitch);
    }
}

void NbaCameraGlide(float x, float y, float z, float yaw_deg, float pitch_deg, float secs) {
  std::lock_guard<std::mutex> g(g_lock);
  if (g_mode.load() != kFree) {   // start from where the camera is now
    if (g_have_game && g_mode.load() == kGame) g_free = Cam::FromView(g_game);
    g_mode = kFree;
  }
  g_glide.from = g_free;
  g_glide.to.eye[0] = x; g_glide.to.eye[1] = y; g_glide.to.eye[2] = z;
  g_glide.to.yaw = yaw_deg / 57.2958f;
  g_glide.to.pitch = pitch_deg / 57.2958f;
  g_glide.t0 = NbaNowMs();
  g_glide.secs = std::fmax(0.05f, secs);
  g_glide.on = true;
}

bool NbaCameraInMatch() { return NbaNowMs() - g_game_seen_at.load() < 1500; }

void NbaCameraDefault() {
  if (g_cam_mode.load()) NbaCameraModeToggle();
  std::lock_guard<std::mutex> g(g_lock);
  CurrentAdjust() = Adjust();
  if (g_mode.load() != kGame) { g_have_written = false; g_give_back = true; }
  g_mode = kGame;
  g_dk.phase = 0;
  REXLOG_INFO("camera: back to the game's camera");
}

void NbaCameraResetOffset() {
  std::lock_guard<std::mutex> g(g_lock);
  CurrentAdjust() = Adjust();
  REXLOG_INFO("camera: offset reset");
}

void NbaCameraInput(ImGuiIO& io) {
  if (g_mode.load() != kFree && !g_cam_mode.load()) return;
  std::lock_guard<std::mutex> g(g_lock);
  Cam& c = g_free;
  const float dt = std::fmin(io.DeltaTime, 0.1f);
  const float speed = (io.KeyShift ? 60.0f : 18.0f) * dt;
  float f[3];
  c.Forward(f);
  const float right[3] = {-f[2], 0.0f, f[0]};
  const float rn = std::sqrt(right[0] * right[0] + right[2] * right[2]) + 1e-6f;
  float move[3] = {0, 0, 0};
  auto add = [&](const float* d, float s) { for (int i = 0; i < 3; ++i) move[i] += d[i] * s; };
  if (ImGui::IsKeyDown(ImGuiKey_Keypad8)) add(f, 1);
  if (ImGui::IsKeyDown(ImGuiKey_Keypad5) || ImGui::IsKeyDown(ImGuiKey_Keypad2)) add(f, -1);
  if (ImGui::IsKeyDown(ImGuiKey_Keypad6)) add(right, 1 / rn);
  if (ImGui::IsKeyDown(ImGuiKey_Keypad4)) add(right, -1 / rn);
  if (ImGui::IsKeyDown(ImGuiKey_Keypad9)) move[1] += 1;
  if (ImGui::IsKeyDown(ImGuiKey_Keypad7)) move[1] -= 1;
  // the pad: right stick looks (always); with the panel open the left stick flies and the
  // triggers go down / up (closed, those still play the game)
  float rx, ry;
  NbaPadRightStick(&rx, &ry);
  if (g_cam_mode.load() && Adjustable(g_mode.load())) {
    Adjust& a = CurrentAdjust();
    int bx = 0, by = 0, lt = 0, rt = 0;
    for (int u = 0; u < 4; ++u) {
      const int x = g_fly_x[u].load(), y = g_fly_y[u].load();
      if (x * x + y * y > bx * bx + by * by) { bx = x; by = y; }
      lt = std::max(lt, g_fly_lt[u].load());
      rt = std::max(rt, g_fly_rt[u].load());
    }
    const float lx = bx / 32767.0f, ly = by / 32767.0f;
    if (std::abs(lx) > 0.2f) a.right += lx * speed;
    if (std::abs(ly) > 0.2f) a.fwd += ly * speed;
    a.up += (rt - lt) / 255.0f * speed;
    if (std::abs(rx) > 0.2f) a.yaw -= rx * 2.2f * dt;
    if (std::abs(ry) > 0.2f) a.pitch = std::fmax(-1.2f, std::fmin(1.2f, a.pitch + ry * 1.6f * dt));
    return;
  }
  if (std::abs(rx) > 0.2f) c.yaw -= rx * 2.2f * dt;
  if (std::abs(ry) > 0.2f) c.pitch = std::fmax(-1.5f, std::fmin(1.5f, c.pitch + ry * 1.6f * dt));
  if (NbaOverlayWantsPad() || g_cam_mode.load()) {
    int bx = 0, by = 0, lt = 0, rt = 0;
    for (int u = 0; u < 4; ++u) {
      const int x = g_fly_x[u].load(), y = g_fly_y[u].load();
      if (x * x + y * y > bx * bx + by * by) { bx = x; by = y; }
      lt = std::max(lt, g_fly_lt[u].load());
      rt = std::max(rt, g_fly_rt[u].load());
    }
    const float lx = bx / 32767.0f, ly = by / 32767.0f;
    if (std::abs(ly) > 0.2f) add(f, ly);
    if (std::abs(lx) > 0.2f) add(right, lx / rn);
    move[1] += (rt - lt) / 255.0f;
  }
  for (int i = 0; i < 3; ++i) c.eye[i] += move[i] * speed;
  // look: right mouse drag anywhere outside the panel
  if (ImGui::IsMouseDown(ImGuiMouseButton_Right) && !io.WantCaptureMouse) {
    c.yaw -= io.MouseDelta.x * 0.005f;
    c.pitch = std::fmax(-1.5f, std::fmin(1.5f, c.pitch - io.MouseDelta.y * 0.005f));
  }
}

void NbaCameraUi() {
  int mode = g_mode.load();
  const int before = mode;
  // one per line: easy to walk with the d-pad, and fits the panel
  ImGui::RadioButton("Game camera", &mode, kGame);
  ImGui::RadioButton("Behind player", &mode, kBehind);
  ImGui::RadioButton("Close behind / first person", &mode, kFirst);
  ImGui::RadioButton("Views", &mode, kView);
  ImGui::RadioButton("Free camera", &mode, kFree);
  if (mode != before && mode == kGame) {
    NbaCameraDefault();   // the game's camera as it is, offset and all gone
  } else if (mode != before) {
    std::lock_guard<std::mutex> g(g_lock);
    if (mode == kFree && g_have_game) g_free = Cam::FromView(g_game);   // start where the game's camera is
    if (mode == kGame) { g_have_written = false; g_give_back = true; }
    g_mode = mode;
  }
  std::lock_guard<std::mutex> g(g_lock);
  ImGui::Separator();
  ImGui::Checkbox("Dunk cam", &g_dunk_cam);
  if (g_dunk_cam) {
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-1);
    ImGui::Combo("##dunkstyle", &g_dunk_style, kDunkStyleNames, kDunkStyles);
  }
  ImGui::Checkbox("Controls follow the camera", &g_stick_follow);
  // (g_lock is already held here)
  if (CurrentAdjust().Any() && ImGui::Button("Reset this view's camera offset")) CurrentAdjust() = Adjust();
  bool cp = g_cam_pause.load();
  if (ImGui::Checkbox("Pause the game in camera mode", &cp)) g_cam_pause = cp;
  ImGui::TextDisabled("Camera mode: tap Share / BACK.  Game camera: Share + R3.");
  if (mode == kDunk) ImGui::TextDisabled("Dunk cam: circling the dunk");
  if (mode == kView) {
    if (ImGui::ArrowButton("##vprev", ImGuiDir_Left)) g_view = (g_view + kViewCount - 1) % kViewCount;
    ImGui::SameLine();
    if (ImGui::ArrowButton("##vnext", ImGuiDir_Right)) g_view = (g_view + 1) % kViewCount;
    ImGui::SameLine();
    ImGui::Text("%s", kViews[g_view]);
    ImGui::SliderFloat("Field of view", &g_fov, 0.0f, 110.0f, g_fov < 1.0f ? "60 deg" : "%.0f deg");
  }
  if (mode == kFirst || mode == kBehind) {
    if (g_bodies.empty()) {
      ImGui::TextDisabled("(no players found yet - start a match)");
    } else {
      // -1 = yours (auto), then each body by number
      const int n = int(g_bodies.size());
      if (ImGui::ArrowButton("##prev", ImGuiDir_Left)) g_follow = g_follow < 0 ? n - 1 : g_follow - 1;
      ImGui::SameLine();
      if (g_follow < 0) ImGui::Text("Your player (P1) - now %s", BodyName(g_auto).c_str());
      else ImGui::Text("Player %d of %d", std::min(g_follow, n - 1) + 1, n);
      ImGui::SameLine();
      if (ImGui::ArrowButton("##next", ImGuiDir_Right)) g_follow = g_follow + 1 >= n ? -1 : g_follow + 1;
    }
    ImGui::SliderFloat("Field of view", &g_fov, 0.0f, 110.0f, g_fov < 1.0f ? "70 deg" : "%.0f deg");
    if (mode == kFirst) ImGui::Checkbox("From the eyes (true first person)", &g_fp_eyes);
    ImGui::TextDisabled("Right stick looks around; faces the way the player runs.");
  } else if (mode == kFree) {
    ImGui::TextDisabled("Numpad 8/5/4/6 move, 7/9 down/up, Shift faster,");
    ImGui::TextDisabled("right mouse drag to look.");
    ImGui::TextDisabled("Pad: right stick looks; with this panel open");
    ImGui::TextDisabled("left stick flies, LT / RT down / up.");
    ImGui::Text("eye %.1f %.1f %.1f  yaw %.0f  pitch %.0f", g_free.eye[0], g_free.eye[1], g_free.eye[2],
                g_free.yaw * 57.2958f, g_free.pitch * 57.2958f);
    ImGui::SliderFloat("Field of view", &g_fov, 0.0f, 110.0f, g_fov < 1.0f ? "game's" : "%.0f deg");
    if (ImGui::Button("Back to where the game camera is") && g_have_game) g_free = Cam::FromView(g_game);
    ImGui::TextDisabled("passes replaced %u, reflections %u", g_replaced.load(), g_mirrored.load());
  } else if (g_have_game) {
    float e[3];
    g_game.Eye(e);
    ImGui::TextDisabled("game camera at %.1f %.1f %.1f", e[0], e[1], e[2]);
  } else {
    ImGui::TextDisabled("(no gameplay camera seen yet - start a match)");
  }
  if (mode != kGame && ImGui::TreeNode("Back of the head on the neck")) {
    ImGui::SliderFloat("right##back", &g_back_dx, -0.3f, 0.3f, "%.2f");
    ImGui::SliderFloat("up##back", &g_back_dy, -0.3f, 0.3f, "%.2f");
    if (ImGui::Button("Back to the default##back")) { g_back_dx = kBackDx; g_back_dy = kBackDy; }
    ImGui::TextDisabled("moves the picture seen from behind a player");
    ImGui::TreePop();
  }
}

void NbaCameraSceneDone(PPCRegister& r1) {
  (void)r1;
  std::lock_guard<std::mutex> g(g_lock);
  if (!g_borrowed) return;
  std::memcpy(g_saved_at[0], g_saved[0], 64);
  std::memcpy(g_saved_at[1], g_saved[1], 16);
  std::memcpy(g_saved_at[2], g_saved[2], 64);
  g_borrowed = false;
}

// The heads: a player's head is a picture card, and which picture (front, side, back three-
// quarter, from a sheet) is in the head state ([player+0x84]+0x90): n > 0 is cell n-1, n < 0 the
// same cell mirrored; 1-5 are front views (expressions), 6 the side, 7 the back three-quarter;
// the small ones 8 back three-quarter, 9 side, 10 front three-quarter, 11 the back. The game doesn't work it out from the camera - its animations carry it, made
// for the game's own sideline camera - so with ours somewhere else (behind the player, say) the
// face was always towards us. Here it's worked out again from where our camera is, every frame
// before the heads are drawn. The head's place is the state's +0xB0.
// Returns the picture wanted (0 = leave it); a small cell (|n| 8-11) isn't written to the state.
int FixHead(uint8_t* base, uint32_t obj, const std::string& name, const Cam& cam) {   // with g_lock held
  if (!Readable(base + obj + 0x84, 4)) return 0;
  const uint32_t st = GetU(base + obj + 0x84);
  if (st < 0x40000000u || !Readable(base + st + 0x90, 0x30)) return 0;
  const int32_t n = int32_t(GetU(base + st + 0x90));
  if (n == 0 || n > 11 || n < -11) return 0;
  const float hx = GetF(base + st + 0xB0), hz = GetF(base + st + 0xB8);
  float fx, fz;
  if (!NbaBodyFacing(hx, hz, &fx, &fz)) return 0;
  float cx = cam.eye[0] - hx, cz = cam.eye[2] - hz;
  const float cn = std::sqrt(cx * cx + cz * cz);
  if (cn < 0.5f) return 0;   // the camera is in the head (first person)
  cx /= cn;
  cz /= cn;
  const float facing_us = fx * cx + fz * cz;   // 1: facing the camera
  const float right = fx * cz - fz * cx;       // > 0: the nose points right on screen
  int want;
  if (facing_us > 0.5f) want = std::abs(n) <= 5 ? std::abs(n) : 5;   // keep the expression
  else if (facing_us > -0.35f) want = right > 0 ? 6 : -6;
  else if (facing_us > -0.85f) want = right > 0 ? 7 : -7;
  else want = 11;   // straight from behind: the back of the head
  static const bool flip = NbaEnvOn("NBAJAM_HEAD_FLIP");   // tests: the other mirror
  if (flip && (std::abs(want) == 6 || std::abs(want) == 7)) want = -want;
  static const int force = std::atoi(NbaEnv("NBAJAM_HEAD_FORCE").c_str());   // research: one cell for all
  if (force) want = force;
  if (want != n && std::abs(want) <= 7) PutU(base + st + 0x90, uint32_t(want));
  static const bool trace = NbaEnvOn("NBAJAM_HEAD_TRACE");
  static std::unordered_map<uint32_t, uint64_t> said;
  if (trace && NbaNowMs() - said[obj] > 500) {
    said[obj] = NbaNowMs();
    REXLOG_INFO("heads: {} at ({:.1f} {:.1f}) facing ({:.2f} {:.2f}) cam ({:.1f} {:.1f}) us {:.2f} right {:.2f}: {} -> {}",
                name, hx, hz, fx, fz, cam.eye[0], cam.eye[2], facing_us, right, n, want);
  }
  return want;
}

void NbaCameraSetView(PPCRegister& r27) {
  static const bool late_only = NbaEnvOn("NBAJAM_CAMERA_LATE_ONLY");   // tests: the old behaviour
  if (late_only) return;
  uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
  std::lock_guard<std::mutex> g(g_lock);
  if ((g_mode.load() == kGame && !g_orbiting) || !g_have_game || (g_paused && !g_cam_mode)) return;
  if (!Readable(base + kParamTable, 4) || r27.u32 != GetU(base + kParamTable)) return;
  uint8_t* view = Param(base, r27.u32, 0xE0);
  if (!view) return;
  View cur;
  cur.Load(view);
  if (!cur.Plausible()) return;
  float ce[3];
  cur.Eye(ce);
  if (!(ce[1] > 8.0f && std::abs(cur.R(1, 0)) < 1e-3f)) return;   // the gameplay camera only
  WriteParams(base, Shown().ToView());
}

// The head card's place: the caller (sub_82818060) has just written the card's matrix at r30 -
// rows of 4 floats, the place in the rows' 4th floats - as the head's place (state +0xB0) moved
// a little towards a camera, so the card is in front of the body. That camera is the game's own
// (its sideline), not ours: from behind a player the head was pushed off to the side of the neck.
// Here the same distance is used, towards our camera. NBAJAM_HEAD_PLACE=0 leaves it (tests).
void PlaceHead(uint8_t* base, uint32_t obj, uint32_t mat, const Cam& cam) {   // with g_lock held
  static const bool off = NbaEnv("NBAJAM_HEAD_PLACE") == "0";
  if (!Readable(base + obj + 0x84, 4) || !Readable(base + mat, 64)) return;
  const uint32_t st = GetU(base + obj + 0x84);
  if (st < 0x40000000u || !Readable(base + st + 0xB0, 12)) return;
  float p[3], t[3], d[3];
  for (int i = 0; i < 3; ++i) {
    p[i] = GetF(base + st + 0xB0 + 4 * i);
    t[i] = GetF(base + mat + 16 * i + 12);
    d[i] = cam.eye[i] - p[i];
  }
  const float k = std::sqrt((t[0] - p[0]) * (t[0] - p[0]) + (t[1] - p[1]) * (t[1] - p[1]) + (t[2] - p[2]) * (t[2] - p[2]));
  const float dn = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
  static const bool trace = NbaEnvOn("NBAJAM_HEAD_TRACE");
  static std::unordered_map<uint32_t, uint64_t> said;
  if (trace && NbaNowMs() - said[obj] > 500) {
    said[obj] = NbaNowMs();
    float ge[3];
    g_game.Eye(ge);
    REXLOG_INFO("heads place: head ({:.2f} {:.2f} {:.2f}) card ({:.2f} {:.2f} {:.2f}) k {:.2f} ours ({:.1f} {:.1f} {:.1f}) "
                "game ({:.1f} {:.1f} {:.1f}) rows ({:.2f} {:.2f} {:.2f}) ({:.2f} {:.2f} {:.2f}) ({:.2f} {:.2f} {:.2f})",
                p[0], p[1], p[2], t[0], t[1], t[2], k, cam.eye[0], cam.eye[1], cam.eye[2], ge[0], ge[1], ge[2],
                GetF(base + mat), GetF(base + mat + 4), GetF(base + mat + 8), GetF(base + mat + 16),
                GetF(base + mat + 20), GetF(base + mat + 24), GetF(base + mat + 32), GetF(base + mat + 36),
                GetF(base + mat + 40));
  }
  if (off || k > 3.0f || dn < 0.5f) return;   // not the small step we know, or our camera is in the head
  for (int i = 0; i < 3; ++i) PutF(base + mat + 16 * i + 12, p[i] + d[i] / dn * k);
}

bool NbaHeadCell(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5, PPCRegister& r30) {
  static const bool off = NbaEnv("NBAJAM_HEAD_ANGLES") == "0";
  if (off) return false;
  uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
  int want = 0;
  float dx = 0.0f, dy = 0.0f;
  {
    std::lock_guard<std::mutex> g(g_lock);
    if ((g_mode.load() == kGame && !g_orbiting) || !g_have_game) return false;   // the game's camera: its own pictures
    const Cam cam = Shown();
    PlaceHead(base, r3.u32, r30.u32, cam);
    want = FixHead(base, r3.u32, "player", cam);
    dx = g_back_dx;
    dy = g_back_dy;
  }
  if (std::abs(want) < 8 || !Readable(base + r4.u32, 16) || !Readable(base + r5.u32, 16)) return false;
  // a small cell: 128 x 128 at (768 + 128 (k % 2), 256 + 128 (k / 2)) on the 1024 x 512 sheet
  const int k = std::abs(want) - 8;
  const float x = (768.0f + 128.0f * float(k % 2)) / 1024.0f, y = (256.0f + 128.0f * float(k / 2)) / 512.0f;
  const bool mirror = want < 0;
  // the back (k 3): moved to sit on the neck; the picture moves right as the window on the sheet moves left
  const float sx = k == 3 ? (mirror ? dx : -dx) * 0.125f : 0.0f, sy = k == 3 ? dy * 0.25f : 0.0f;
  const float u[4] = {mirror ? -0.125f : 0.125f, 0, 0, (mirror ? x + 0.125f : x) + sx};
  const float v[4] = {0, 0.25f, 0, y + sy};
  for (int i = 0; i < 4; ++i) {
    PutF(base + r4.u32 + 4 * i, u[i]);
    PutF(base + r5.u32 + 4 * i, v[i]);
  }
  return true;   // the function's own work is done
}

bool NbaCameraStick(float* x, float* y) {
  std::lock_guard<std::mutex> g(g_lock);
  const int mode = g_mode.load();
  if (!g_stick_follow || !g_have_game || g_paused || !(mode == kFirst || mode == kBehind || mode == kView)) return false;
  // where the stick points on the court as we see it: forward F and right R = (-Fz, Fx)
  float f[3], gf[3];
  g_free.Forward(f);
  Cam::FromView(g_game).Forward(gf);
  float fn = std::sqrt(f[0] * f[0] + f[2] * f[2]), gn = std::sqrt(gf[0] * gf[0] + gf[2] * gf[2]);
  if (fn < 0.05f) {   // looking straight down: the screen's up is the camera's yaw
    f[0] = std::sin(g_free.yaw); f[2] = std::cos(g_free.yaw); fn = 1.0f;
  }
  if (gn < 0.05f) return false;
  const float Fx = f[0] / fn, Fz = f[2] / fn, Gx = gf[0] / gn, Gz = gf[2] / gn;
  const float wx = *y * Fx + *x * -Fz, wz = *y * Fz + *x * Fx;
  // and back into the game's terms
  *y = wx * Gx + wz * Gz;
  *x = wx * -Gz + wz * Gx;
  return true;
}

int NbaCameraYourHudSlot() {
  uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
  if (!Readable(base + kP1Slot, 1)) return -1;
  const uint8_t f = base[kP1Slot];
  return f == 0 || f == 4 ? f / 4 : -1;
}

int NbaCameraRole(float x, float z) {
  uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
  if (!Readable(base + kP1Slot, 1)) return -1;
  const uint8_t f = base[kP1Slot];
  if (f != 0 && f != 4) return -1;
  const int you = f / 4;
  for (int slot = 0; slot < 2; ++slot) {
    const uint32_t at = kSlotPos[slot];
    if (!Readable(base + at, 12)) continue;
    const float dx = GetF(base + at) - x, dz = GetF(base + at + 8) - z;
    if (dx * dx + dz * dz < 2.0f * 2.0f) return slot == you ? 0 : 1;
  }
  return -1;
}

void NbaInputFilter(uint32_t user, rex::input::X_INPUT_STATE* state) {
  auto& pad = state->gamepad;
  if (user < 4) {
    g_fly_x[user] = static_cast<int16_t>(pad.thumb_lx);
    g_fly_y[user] = static_cast<int16_t>(pad.thumb_ly);
    g_fly_lt[user] = pad.left_trigger;
    g_fly_rt[user] = pad.right_trigger;
  }
  NbaPadRecordRaw(user, static_cast<uint16_t>(pad.buttons), pad.left_trigger);
  pad.buttons = static_cast<uint16_t>(pad.buttons) & ~uint16_t(0x0400);   // guide / touchpad: the panel's, not the game's
  // RB held in a match: RB + d-pad is the live player swap's (live_tweaks.cpp), so the d-pad
  // is held back; RB itself always reaches the game (character select pages with it)
  if ((pad.buttons & 0x0200) && NbaCameraInMatch())
    pad.buttons = static_cast<uint16_t>(pad.buttons) & ~uint16_t(0x000F);
  if (NbaOverlayWantsPad() || g_cam_mode.load()) {   // the F10 panel / camera mode: a still pad for the game
    // ...but the right stick still turns our camera (the panel doesn't use it), so a view can
    // be tried out with the panel up
    NbaPadSetRightStick(user, static_cast<int16_t>(pad.thumb_rx), static_cast<int16_t>(pad.thumb_ry));
    pad.buttons = uint16_t(0);
    pad.left_trigger = 0;
    pad.right_trigger = 0;
    pad.thumb_lx = int16_t(0); pad.thumb_ly = int16_t(0);
    pad.thumb_rx = int16_t(0); pad.thumb_ry = int16_t(0);
    if (g_press_start.load() > 0 && user == 0) {
      pad.buttons = uint16_t(0x0010);   // START
      g_press_start.fetch_sub(1);
    }
    return;
  }
  NbaPadSetRightStick(user, static_cast<int16_t>(pad.thumb_rx), static_cast<int16_t>(pad.thumb_ry));
  if (g_press_start.load() > 0 && user == 0) {   // leaving camera mode: START again to carry on
    pad.buttons = uint16_t(pad.buttons | 0x0010);
    g_press_start.fetch_sub(1);
  }
  float x = static_cast<int16_t>(pad.thumb_lx) / 32767.0f, y = static_cast<int16_t>(pad.thumb_ly) / 32767.0f;
  if ((x != 0 || y != 0) && NbaCameraStick(&x, &y)) {
    pad.thumb_lx = static_cast<int16_t>(std::fmax(-1.0f, std::fmin(1.0f, x)) * 32767.0f);
    pad.thumb_ly = static_cast<int16_t>(std::fmax(-1.0f, std::fmin(1.0f, y)) * 32767.0f);
  }
}

void NbaVibrationUi() {
  bool vib = g_vibration.load();
  if (ImGui::Checkbox("Controller vibration", &vib)) g_vibration = vib;
}

bool NbaVibrationFilter(uint32_t, rex::input::X_INPUT_VIBRATION*) { return g_vibration.load(); }

std::vector<std::pair<std::string, uint32_t>> NbaCameraPlayerList() {
  std::lock_guard<std::mutex> g(g_lock);
  return g_players;
}

uint32_t NbaDunkCamCount() { return g_dunk_cam_count.load(); }
