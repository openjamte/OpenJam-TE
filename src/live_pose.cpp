// NBA JAM: On Fire Edition - the players' live world-space skeletons
//
// Every frame sub_82653AC0 poses each player: it blends the last two animation updates and
// writes a world-space skeleton to *(skeleton + 104) - 59 or 61 joints of 48 bytes: scale
// (x y z), rotation quaternion (x y z w), position (x y z), big-endian. A named player object
// points at its skeleton object at +0x84. The joint order is fixed per model (59: ...; 61 adds
// LeftFootEnd and RightFootEnd); Hips is joint 0 and Head joint 16 in both. The pose hook
// (src/pose_probe.cpp) tells us each skeleton's joint count.
//
// Bone axes, measured on upright players: the Head's and the Hips' local +y points the way the
// player faces, local +x up. See docs/RUNTIME_FINDINGS.md in the editor repo ("World-space
// poses and facing") and its tools/pose_research.

#include "live_pose.h"

#include "guest_base.h"
#include "host.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>

#include <rex/logging.h>

namespace {

constexpr uint32_t kSkeletonPtr = 0x84;   // in the named player object
constexpr uint32_t kPoseBuffer = 104;     // in the skeleton object
constexpr uint32_t kJointSize = 48;
constexpr int kHips = 0, kHead = 16;

// skeleton object -> joint count; a small open table, written by the game's thread
struct Slot {
  std::atomic<uint32_t> skeleton{0}, joints{0};
  std::atomic<uint64_t> seen{0};   // NbaNowMs when last posed
};
Slot g_slots[64];

// Each skeleton's joint sizes as the blend wrote them (NbaLivePoseDone), kept before hiding zeroes
// them in the game's copy. Indexed like g_slots. Only the sizes: copies of whole poses taken
// there caught hands and fingers before a later pass of the frame set them.
struct Snapshot {
  uint32_t skeleton = 0, joints = 0;
  uint32_t zeroed = 0;   // the buffer whose sizes hiding zeroed (0 = none): put back before the next blend
  float scale[61][3];
};
Snapshot g_snap[64];
std::mutex g_snap_lock;
std::atomic<bool> g_hide{false};

int SlotOf(uint32_t skeleton) {
  const uint32_t h = (skeleton >> 4) * 2654435761u;
  for (uint32_t i = 0; i < 64; ++i) {
    const uint32_t k = (h + i) & 63;
    const uint32_t at = g_slots[k].skeleton.load(std::memory_order_acquire);
    if (at == skeleton) return int(k);
    if (at == 0) return -1;
  }
  return -1;
}

uint32_t JointsOf(uint32_t skeleton) {
  const uint32_t h = (skeleton >> 4) * 2654435761u;
  for (uint32_t i = 0; i < 64; ++i) {
    Slot& s = g_slots[(h + i) & 63];
    const uint32_t at = s.skeleton.load(std::memory_order_acquire);
    if (at == skeleton) return s.joints.load(std::memory_order_relaxed);
    if (at == 0) return 0;
  }
  return 0;
}

uint8_t* Base() { return reinterpret_cast<uint8_t*>(NbaGuestBase()); }

bool Plausible(uint32_t at, uint32_t n) {   // in guest memory and mapped (objects get freed)
  return at >= 0x40000000u && uint64_t(at) + n <= 0x100000000ull &&
         NbaReadable(reinterpret_cast<const void*>(Base() + at), n);
}

uint32_t U32(uint32_t at) {
  uint32_t v;
  std::memcpy(&v, Base() + at, 4);
  return __builtin_bswap32(v);
}

float F32(uint32_t at) {
  const uint32_t u = U32(at);
  float f;
  std::memcpy(&f, &u, 4);
  return f;
}

// The pose buffer of a named player, or 0.
uint32_t Buffer(uint32_t player) {
  if (!Plausible(player + kSkeletonPtr, 4)) return 0;
  const uint32_t skel = U32(player + kSkeletonPtr);
  if (!Plausible(skel + kPoseBuffer, 4)) return 0;
  const uint32_t joints = JointsOf(skel);
  if (joints != 59 && joints != 61) return 0;
  const uint32_t buf = U32(skel + kPoseBuffer);
  return Plausible(buf, joints * kJointSize) ? buf : 0;
}

void Position(uint32_t buf, int joint, float out[3]) {
  for (int k = 0; k < 3; ++k) out[k] = F32(buf + joint * kJointSize + 32 + 4 * k);
}

// The joint's local axis `axis` (0 x, 1 y, 2 z) in world space: that column of R(q).
void Axis(uint32_t buf, int joint, int axis, float out[3]) {
  const uint32_t q = buf + joint * kJointSize + 16;
  float x = F32(q), y = F32(q + 4), z = F32(q + 8), w = F32(q + 12);
  const float n = std::sqrt(x * x + y * y + z * z + w * w);
  if (n > 0) { x /= n; y /= n; z /= n; w /= n; }
  if (axis == 0) {
    out[0] = 1 - 2 * (y * y + z * z); out[1] = 2 * (x * y + z * w); out[2] = 2 * (x * z - y * w);
  } else if (axis == 1) {
    out[0] = 2 * (x * y - z * w); out[1] = 1 - 2 * (x * x + z * z); out[2] = 2 * (y * z + x * w);
  } else {
    out[0] = 2 * (x * z + y * w); out[1] = 2 * (y * z - x * w); out[2] = 1 - 2 * (x * x + y * y);
  }
}

bool Fill(uint32_t player, uint32_t buf, NbaLivePose* out) {
  out->player = player;
  Position(buf, kHips, out->hips);
  Position(buf, kHead, out->head);
  Axis(buf, kHead, 1, out->head_fwd);
  Axis(buf, kHead, 0, out->head_up);
  float f[3];
  Axis(buf, kHips, 1, f);
  const float n = std::sqrt(f[0] * f[0] + f[2] * f[2]);
  out->facing[0] = n > 0.3f ? f[0] / n : 0.0f;   // hips tipped over (lying, flipping): no facing
  out->facing[1] = n > 0.3f ? f[2] / n : 0.0f;
  return std::isfinite(out->hips[0]) && std::isfinite(out->head[1]);
}

}  // namespace

static bool ReadCamera(float view[16], float proj[16]);

namespace {

// The camera, but never a bare identity view: other draws set the same parameter between the
// world's, and now and then it reads as one (no turn, at the origin). No game camera is that - the
// last real one stands in. One per thread that reads it.
struct CameraKeeper {
  float view[16], proj[16];
  bool have = false;
  bool Read(float v[16], float p[16]) {
    if (!ReadCamera(v, p)) return false;
    bool identity = true;
    for (int i = 0; i < 16 && identity; ++i) identity = v[i] == ((i % 5) == 0 ? 1.0f : 0.0f);
    if (identity) {
      if (!have) return false;
      std::memcpy(v, view, sizeof(view));
      std::memcpy(p, proj, sizeof(proj));
      return true;
    }
    std::memcpy(view, v, sizeof(view));
    std::memcpy(proj, p, sizeof(proj));
    have = true;
    return true;
  }
};

// Whole frames. The game poses its skeletons one after another through its frame, and later
// passes of the frame still set hands and fingers after a skeleton's blend: a read at any moment
// catches some players in this frame and some in the last, and one just posed without its
// fingers. Just before the game blends a skeleton again, its buffer holds the last frame's pose,
// finished. So each is copied there; when one comes round again, the last frame is all in, and
// it goes out with the camera of that moment (the one it was drawn with).
std::mutex g_frame_lock;        // all of these
NbaLiveFrame g_building;        // this frame's: each skeleton's last pose, as it starts its blend
bool g_building_done[8] = {};   // ...and which have been blended since
int g_last_n = 0;               // how many the last frame had
CameraKeeper g_frame_camera;    // (the game's thread)
uint64_t g_frame_id = 0;
NbaLiveFrame g_frame;           // the latest whole frame

bool ReadSkeleton(uint32_t skeleton, uint32_t joints, NbaLiveSkeleton* out) {
  if (joints != 59 && joints != 61) return false;
  if (!Plausible(skeleton + kPoseBuffer, 4)) return false;
  const uint32_t buf = U32(skeleton + kPoseBuffer);
  if (!Plausible(buf, joints * kJointSize)) return false;
  NbaLiveSkeleton& k = *out;
  k.skeleton = skeleton;
  k.joints = int(joints);
  for (uint32_t j = 0; j < joints; ++j) {
    const uint32_t r = buf + j * kJointSize;
    k.s[j] = F32(r);
    for (int c = 0; c < 4; ++c) k.q[j][c] = F32(r + 16 + 4 * c);
    for (int c = 0; c < 3; ++c) k.p[j][c] = F32(r + 32 + 4 * c);
    if (!std::isfinite(k.s[j]) || !std::isfinite(k.p[j][0]) || !std::isfinite(k.q[j][3])) return false;
  }
  return true;
}

void Gather(uint32_t skeleton, uint32_t joints) {   // the game's thread, before the blend
  std::lock_guard<std::mutex> g(g_frame_lock);
  bool again = false;
  for (int k = 0; k < g_building.n && !again; ++k) again = g_building.skels[k].skeleton == skeleton;
  if (again) {
    g_building.id = ++g_frame_id;
    g_building.ms = NbaNowMs();
    g_frame = g_building;
    g_last_n = g_building.n;
    g_building.n = 0;
  }
  if (g_building.n == 0) g_building.cam_ok = g_frame_camera.Read(g_building.V, g_building.P);
  if (g_building.n >= 8) return;
  if (!ReadSkeleton(skeleton, joints, &g_building.skels[g_building.n])) return;
  g_building_done[g_building.n] = false;
  ++g_building.n;
}

void Blended(uint32_t skeleton) {   // the game's thread, after the blend
  std::lock_guard<std::mutex> g(g_frame_lock);
  for (int k = 0; k < g_building.n; ++k)
    if (g_building.skels[k].skeleton == skeleton) g_building_done[k] = true;
}

}  // namespace

bool NbaLiveLatestFrame(NbaLiveFrame* out) {
  std::lock_guard<std::mutex> g(g_frame_lock);
  if (!g_frame.id || NbaNowMs() - g_frame.ms > 250) return false;
  *out = g_frame;
  return true;
}

bool NbaLiveNewestPose(uint32_t skeleton, NbaLiveSkeleton* out) {
  std::lock_guard<std::mutex> g(g_frame_lock);   // (holds off its next blend while we read)
  bool all_done = g_building.n >= g_last_n;
  int at = -1;
  for (int k = 0; k < g_building.n; ++k) {
    all_done = all_done && g_building_done[k];
    if (g_building.skels[k].skeleton == skeleton) at = k;
  }
  if (at >= 0 && !all_done) {   // blended again, the frame not done: the last frame's
    *out = g_building.skels[at];
    return true;
  }
  return ReadSkeleton(skeleton, JointsOf(skeleton), out);   // as it is: the newest frame's, whole
}

// The skeleton being posed on this thread just now (between the blend's start and end), 0 if none:
// what the clips evaluated meanwhile belong to (src/anim_probe.cpp)
thread_local uint32_t t_posing = 0;
uint32_t NbaLivePosing() { return t_posing; }

void NbaLivePoseSeen(uint32_t skeleton, uint32_t joints) {
  t_posing = skeleton;
  const uint32_t h = (skeleton >> 4) * 2654435761u;
  for (uint32_t i = 0; i < 64; ++i) {
    Slot& s = g_slots[(h + i) & 63];
    uint32_t at = s.skeleton.load(std::memory_order_acquire);
    if (at == skeleton || (at == 0 && s.skeleton.compare_exchange_strong(at, skeleton))) {
      s.joints.store(joints, std::memory_order_relaxed);
      s.seen.store(NbaNowMs(), std::memory_order_relaxed);
      // Before the game blends: the sizes hiding took away go back. Some moves blend from the
      // pose already there (out of a dunk) - from zeroed sizes that left bodies in shards.
      std::lock_guard<std::mutex> g(g_snap_lock);
      Snapshot& snap = g_snap[(h + i) & 63];
      if (snap.zeroed && snap.skeleton == skeleton && Plausible(snap.zeroed, snap.joints * kJointSize))
        for (uint32_t j = 0; j < snap.joints; ++j)
          for (int c = 0; c < 3; ++c) {
            uint32_t u;
            std::memcpy(&u, &snap.scale[j][c], 4);
            u = __builtin_bswap32(u);
            std::memcpy(Base() + snap.zeroed + j * kJointSize + 4 * c, &u, 4);
          }
      snap.zeroed = 0;
      Gather(skeleton, joints);   // (its sizes back first)
      return;
    }
  }
}

bool NbaLivePoseOf(uint32_t player, NbaLivePose* out) {
  const uint32_t buf = Buffer(player);
  return buf && Fill(player, buf, out);
}

bool NbaLivePoseNear(const std::vector<uint32_t>& players, float x, float y, float z, float within,
                     NbaLivePose* out) {
  uint32_t best = 0, best_buf = 0;
  float best_d = within * within;
  for (const uint32_t p : players) {
    const uint32_t buf = Buffer(p);
    if (!buf) continue;
    const float dx = F32(buf + 32) - x, dy = F32(buf + 36) - y, dz = F32(buf + 40) - z;
    const float d = dx * dx + dy * dy + dz * dz;   // height too: a dunker is right over a defender
    if (d < best_d) { best_d = d; best = p; best_buf = buf; }
  }
  return best && Fill(best, best_buf, out);
}

static bool ReadCamera(float view[16], float proj[16]) {
  // the camera parameters: table at *(0x82BCFBF0), entries -> parameter, value at +76
  if (!Plausible(0x82BCFBF0, 4)) return false;
  const uint32_t table = U32(0x82BCFBF0);
  float* outs[2] = {view, proj};
  const uint32_t offs[2] = {0xE0, 0xDC};
  for (int m = 0; m < 2; ++m) {
    if (!Plausible(table + offs[m], 4)) return false;
    const uint32_t param = U32(table + offs[m]);
    if (!Plausible(param + 76, 4)) return false;
    const uint32_t at = U32(param + 76);
    if (!Plausible(at, 64)) return false;
    for (int i = 0; i < 16; ++i) outs[m][i] = F32(at + 4 * i);
  }
  return std::isfinite(view[15]) && std::isfinite(proj[15]) && proj[11] != 0;
}

void NbaLivePoseDone(uint32_t skeleton) {
  t_posing = 0;
  Blended(skeleton);
  const int k = SlotOf(skeleton);
  if (k < 0) return;
  const uint32_t joints = g_slots[k].joints.load(std::memory_order_relaxed);
  if (joints != 59 && joints != 61) return;
  if (!Plausible(skeleton + kPoseBuffer, 4)) return;
  const uint32_t buf = U32(skeleton + kPoseBuffer);
  if (!Plausible(buf, joints * kJointSize)) return;
  {
    std::lock_guard<std::mutex> g(g_snap_lock);
    Snapshot& s = g_snap[k];
    // still zeroed by us (the game came here without the blend's start, where they go back):
    // the zeros are ours, not sizes - keep the ones we have
    const bool ours = s.zeroed == buf && s.skeleton == skeleton && s.joints == joints;
    s.skeleton = skeleton;
    s.joints = joints;
    for (uint32_t j = 0; j < joints; ++j)
      for (int c = 0; c < 3; ++c) {
        const float v = F32(buf + j * kJointSize + 4 * c);
        if (!ours || v != 0.0f) s.scale[j][c] = v;
      }
  }
  // Hiding: no size, so whatever the game draws with this pose shrinks to points; where the
  // joints are and which way they turn stay as they were (the cameras, and the game, use those).
  // The sizes go back before the next blend (NbaLivePoseSeen).
  if (g_hide.load(std::memory_order_relaxed)) {
    for (uint32_t j = 0; j < joints; ++j) std::memset(Base() + buf + j * kJointSize, 0, 12);
    std::lock_guard<std::mutex> g(g_snap_lock);
    g_snap[k].zeroed = buf;
  }
}
void NbaLivePoseHide(bool hide) { g_hide = hide; }

int NbaLiveSkeletons(NbaLiveSkeleton* out, int max) {
  // read as they are now: once a frame is drawn every pass has written its joints (copies taken
  // inside the game's frame caught hands and fingers before a later pass set them)
  const uint64_t now = NbaNowMs();
  int n = 0;
  std::lock_guard<std::mutex> g(g_snap_lock);
  for (int i = 0; i < 64 && n < max; ++i) {
    const Slot& slot = g_slots[i];
    const uint32_t skel = slot.skeleton.load(std::memory_order_acquire);
    const uint32_t joints = slot.joints.load(std::memory_order_relaxed);
    if (!skel || (joints != 59 && joints != 61)) continue;
    if (now - slot.seen.load(std::memory_order_relaxed) > 250) continue;   // not posed lately: gone
    if (!Plausible(skel + kPoseBuffer, 4)) continue;
    const uint32_t buf = U32(skel + kPoseBuffer);
    if (!Plausible(buf, joints * kJointSize)) continue;
    const Snapshot& s = g_snap[i];
    const bool sizes = s.skeleton == skel && s.joints == joints;   // the sizes the blend wrote
    NbaLiveSkeleton& k = out[n];
    k.skeleton = skel;
    k.joints = int(joints);
    bool ok = true;
    for (uint32_t j = 0; j < joints && ok; ++j) {
      const uint32_t r = buf + j * kJointSize;
      k.s[j] = F32(r);
      if (!(k.s[j] > 0.01f) && sizes) k.s[j] = s.scale[j][0];   // zeroed by hiding
      for (int c = 0; c < 4; ++c) k.q[j][c] = F32(r + 16 + 4 * c);
      for (int c = 0; c < 3; ++c) k.p[j][c] = F32(r + 32 + 4 * c);
      ok = std::isfinite(k.s[j]) && std::isfinite(k.p[j][0]) && std::isfinite(k.q[j][3]);
    }
    if (ok) ++n;
  }
  return n;
}

bool NbaLiveCamera(float view[16], float proj[16]) {
  static CameraKeeper keeper;   // the renderer's thread
  return keeper.Read(view, proj);
}

uint32_t NbaLiveSkeletonOf(uint32_t player) {
  return Plausible(player + kSkeletonPtr, 4) ? U32(player + kSkeletonPtr) : 0;
}
