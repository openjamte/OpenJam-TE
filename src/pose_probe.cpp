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

#include <rex/logging.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>

namespace {

bool On() {
  static const bool on = NbaEnvOn("NBAJAM_POSE_PROBE");
  return on;
}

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
  if (!On()) return;
  const uint64_t n = g_blends.fetch_add(1);
  const uint32_t obj = r30.u32, joints = r29.u32;
  const uint32_t out = Load32(obj + 104);
  const float frac = LoadF(r1.u32 + 1660);
  if (n < 24) {
    REXLOG_INFO("pose probe #{}: obj 0x{:08X} out 0x{:08X} joints {} frac {:.3f} +128={}",
                n, obj, out, joints, frac, Load32(obj + 128));
  }
  std::lock_guard<std::mutex> guard(g_lock);
  Seen& s = g_seen[obj];
  s.calls++;
  s.out = out;
  s.joints = joints;
  s.frac = frac;
  Report(NbaNowMs());
}

// After the blend loop: the written pose, joint 0's position, for the summary.
void NbaPoseBlendDone(PPCRegister& r30) {
  if (!On()) return;
  const uint32_t out = Load32(r30.u32 + 104);
  if (out < 0x40000000u) return;
  std::lock_guard<std::mutex> guard(g_lock);
  Seen& s = g_seen[r30.u32];
  // record layout: scale +0, rotation +16, position +32
  s.hips[0] = LoadF(out + 32);
  s.hips[1] = LoadF(out + 36);
  s.hips[2] = LoadF(out + 40);
}
