// NBA JAM: On Fire Edition - world-space pose probe (diagnostic, NBAJAM_POSE_PROBE=1)
//
// Each player's world-space skeleton (48-byte joints: scale, rotation quaternion, position)
// is written by sub_82653AC0, which blends two stored poses by a fraction (f1) and writes
// the result to the array at *(this + 104), one joint per loop pass (sub_8264F328 copies a
// joint and adds an offset to its position). See docs/RUNTIME_FINDINGS.md in the editor
// repo ("World-space poses and facing").
//
// This logs which objects it runs for, where it writes, how many joints and the fraction:
// the first calls, then once a second a summary per object - enough to tell which buffer
// holds the pose drawn this frame.

#include "pose_probe.h"

#include "guest_base.h"
#include "host.h"
#include "live_pose.h"

#include <rex/logging.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <vector>

namespace {

bool Logging() {
  static const bool on = NbaEnvOn("NBAJAM_POSE_PROBE");
  return on;
}

// NBAJAM_POSE_DUMP=1: keep the last few frames' poses and camera, written beside a render
// capture when it's taken (NbaPoseDumpWrite).
bool Keeping() {
  static const bool on = NbaEnvOn("NBAJAM_POSE_DUMP");
  return on;
}

bool On() { return Logging() || Keeping(); }

uint32_t Load32(uint32_t at) {
  uint32_t v;
  std::memcpy(&v, reinterpret_cast<uint8_t*>(NbaGuestBase()) + at, 4);
  return __builtin_bswap32(v);
}

float LoadF(uint32_t at) {
  const uint32_t u = Load32(at);
  float f;
  std::memcpy(&f, &u, 4);
  return f;
}

struct Seen {
  uint64_t calls = 0;
  uint32_t out = 0, joints = 0;
  float frac = 0;
  float hips[3] = {0, 0, 0};
};

std::mutex g_lock;
std::map<uint32_t, Seen> g_seen;   // by object (r30)

// Kept frames (NBAJAM_POSE_DUMP): every posed object of one frame, and the camera.
struct Posed {
  uint32_t obj, out, joints;
  std::vector<uint8_t> bytes;   // joints * 48, as in guest memory (big-endian)
};
struct Frame {
  uint64_t ms = 0;
  uint8_t view[64] = {}, proj[64] = {};
  std::vector<Posed> posed;
};
Frame g_building;
std::deque<Frame> g_kept;   // newest last
std::map<uint32_t, uint32_t> g_joints;   // object -> joint count, from NbaPoseBlend

bool Readable(uint32_t at, uint32_t n) {
  return at >= 0x40000000u && uint64_t(at) + n <= 0x100000000ull;
}

// The game's camera parameters (as camera.cpp reads them): table at *(0x82BCFBF0), each
// entry -> parameter, value at *(param + 76); +0xE0 View, +0xDC Projection.
bool CameraParam(uint32_t off, uint8_t out[64]) {
  const uint32_t table = Load32(0x82BCFBF0);
  if (!Readable(table + off, 4)) return false;
  const uint32_t param = Load32(table + off);
  if (!Readable(param + 76, 4)) return false;
  const uint32_t buf = Load32(param + 76);
  if (!Readable(buf, 64)) return false;
  std::memcpy(out, reinterpret_cast<uint8_t*>(NbaGuestBase()) + buf, 64);
  return true;
}

void Keep(uint32_t obj, uint32_t out) {   // g_lock held
  for (const Posed& p : g_building.posed) {
    if (p.obj == obj) {   // an object again: the frame before is complete
      CameraParam(0xE0, g_building.view);
      CameraParam(0xDC, g_building.proj);
      g_kept.push_back(std::move(g_building));
      while (g_kept.size() > 6) g_kept.pop_front();
      g_building = Frame{};
      break;
    }
  }
  const auto it = g_joints.find(obj);
  if (it == g_joints.end() || !Readable(out, it->second * 48)) return;
  if (g_building.posed.empty()) g_building.ms = NbaNowMs();
  Posed p{obj, out, it->second, {}};
  const uint8_t* src = reinterpret_cast<uint8_t*>(NbaGuestBase()) + out;
  p.bytes.assign(src, src + it->second * 48);
  g_building.posed.push_back(std::move(p));
}
std::atomic<uint64_t> g_entries{0}, g_blends{0};
uint64_t g_next_report = 0;

void Report(uint64_t now) {   // g_lock held
  if (now < g_next_report) return;
  g_next_report = now + 1000;
  REXLOG_INFO("pose probe: {} calls, {} blends in all; {} objects this second",
              g_entries.load(), g_blends.load(), g_seen.size());
  for (const auto& [obj, s] : g_seen) {
    REXLOG_INFO("pose probe:   obj 0x{:08X} x{} out 0x{:08X} joints {} frac {:.3f} "
                "joint0 pos ({:.2f} {:.2f} {:.2f})",
                obj, s.calls, s.out, s.joints, s.frac, s.hips[0], s.hips[1], s.hips[2]);
  }
  g_seen.clear();
}

}  // namespace

void NbaPoseBlendEntry(PPCRegister& r3) {
  (void)r3;
  if (!On()) return;
  g_entries++;
}

void NbaPoseBlend(PPCRegister& r1, PPCRegister& r29, PPCRegister& r30) {
  NbaLivePoseSeen(r30.u32, r29.u32);   // always: the camera reads skeletons (src/live_pose.cpp)
  if (!On()) return;
  const uint64_t n = g_blends.fetch_add(1);
  const uint32_t obj = r30.u32, joints = r29.u32;
  const uint32_t out = Load32(obj + 104);
  const float frac = LoadF(r1.u32 + 1660);
  if (!Logging()) {
    std::lock_guard<std::mutex> guard(g_lock);
    g_joints[obj] = joints;
    return;
  }
  if (n < 24) {
    REXLOG_INFO("pose probe #{}: obj 0x{:08X} out 0x{:08X} joints {} frac {:.3f} +128={}",
                n, obj, out, joints, frac, Load32(obj + 128));
  }
  std::lock_guard<std::mutex> guard(g_lock);
  g_joints[obj] = joints;
  Seen& s = g_seen[obj];
  s.calls++;
  s.out = out;
  s.joints = joints;
  s.frac = frac;
  Report(NbaNowMs());
}

// After the blend loop: the written pose, joint 0's position, for the summary.
void NbaPoseBlendDone(PPCRegister& r30) {
  NbaLivePoseDone(r30.u32);   // always: kept for our renderer, hidden if asked (src/live_pose.cpp)
  if (!On()) return;
  const uint32_t out = Load32(r30.u32 + 104);
  if (out < 0x40000000u) return;
  std::lock_guard<std::mutex> guard(g_lock);
  if (Keeping()) Keep(r30.u32, out);
  if (!Logging()) return;
  Seen& s = g_seen[r30.u32];
  // record layout: scale +0, rotation +16, position +32
  s.hips[0] = LoadF(out + 32);
  s.hips[1] = LoadF(out + 36);
  s.hips[2] = LoadF(out + 40);
}

// File layout (all counts little-endian; poses and matrices as the game keeps them, big-endian):
// "POSE" u32 frames; per frame: u64 ms, u32 objects, view[64], proj[64]; per object:
// u32 obj, u32 out, u32 joints, joints * 48 bytes. Frames oldest first.
void NbaPoseDumpWrite(const std::filesystem::path& path) {
  if (!Keeping()) return;
  std::lock_guard<std::mutex> guard(g_lock);
  std::ofstream f(path, std::ios::binary);
  auto u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
  f.write("POSE", 4);
  u32(uint32_t(g_kept.size()));
  for (const Frame& fr : g_kept) {
    f.write(reinterpret_cast<const char*>(&fr.ms), 8);
    u32(uint32_t(fr.posed.size()));
    f.write(reinterpret_cast<const char*>(fr.view), 64);
    f.write(reinterpret_cast<const char*>(fr.proj), 64);
    for (const Posed& p : fr.posed) {
      u32(p.obj);
      u32(p.out);
      u32(p.joints);
      f.write(reinterpret_cast<const char*>(p.bytes.data()), std::streamsize(p.bytes.size()));
    }
  }
  REXLOG_INFO("pose dump: {} frames -> {}", g_kept.size(), path.string());
}
