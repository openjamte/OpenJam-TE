// NBA JAM: On Fire Edition - animation codec probe (diagnostic, NBAJAM_ANIM_PROBE=1)
//
// Counts calls to the functions next to the VBR2 animation codec's type function
// (sub_828BE758 returns 'VBR2') and logs the first few calls' arguments, to tell
// which run every frame and what they are given. Off unless the variable is set.

#include "anim_probe.h"

#include "guest_base.h"
#include "host.h"

#include <rex/logging.h>

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

namespace {

struct Site {
  const char* name;
  std::atomic<uint64_t> calls{0};
};

Site g_sites[kAnimProbeSites] = {
    {"828BE768"}, {"828BEB48"}, {"828BEDD0"}, {"828BEF30"}, {"828BF138"},
    {"828BF2A8"}, {"828BF418"}, {"828BF720"}, {"828BF970"}, {"828BF0A8"},
};

bool On() {
  static const bool on = NbaEnvOn("NBAJAM_ANIM_PROBE");
  return on;
}

void Report() {
  static uint64_t next = 0;
  const uint64_t now = NbaNowMs();
  if (now < next) return;
  next = now + 5000;
  REXLOG_INFO("anim probe: {} {} {} {} {} {} {} {} {} {}",
              g_sites[0].calls.load(), g_sites[1].calls.load(), g_sites[2].calls.load(),
              g_sites[3].calls.load(), g_sites[4].calls.load(), g_sites[5].calls.load(),
              g_sites[6].calls.load(), g_sites[7].calls.load(), g_sites[8].calls.load(),
              g_sites[9].calls.load());
}

}  // namespace

void NbaAnimProbe(int site, PPCRegister& r3, PPCRegister& r4, PPCRegister& r5,
                  PPCRegister& r6, PPCRegister& r7) {
  if (!On()) return;
  const uint64_t n = g_sites[site].calls.fetch_add(1);
  if (n < 6) {
    REXLOG_INFO("anim probe {} #{}: r3=0x{:08X} r4=0x{:08X} r5=0x{:08X} r6=0x{:08X} r7=0x{:08X}",
                g_sites[site].name, n, r3.u32, r4.u32, r5.u32, r6.u32, r7.u32);
  }
  Report();
}

// ---------------------------------------------------------------- capture
// NBAJAM_ANIM_CAPTURE=1: at the entry of sub_828BF970, by which time sub_828BF418
// has written this evaluation's rotations, write a record to anim_capture.bin
// beside the executable: magic, r3/r4/r5, the clip pointer at state+72, then
// 0x200 bytes of the decoder state and 0x1000 bytes of the pose buffer.
namespace {

bool CaptureOn() {
  static const bool on = NbaEnvOn("NBAJAM_ANIM_CAPTURE");
  return on;
}

bool Readable(const void* p, size_t n) {
#ifdef _WIN32
  MEMORY_BASIC_INFORMATION mbi{};
  if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
  if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
  return reinterpret_cast<const uint8_t*>(p) + n <=
         reinterpret_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
#else
  (void)p; (void)n;
  return true;
#endif
}

void Capture(uint32_t r3, uint32_t r4, uint32_t r5) {
  static std::atomic<int> records{0};
  static FILE* f = nullptr;
  if (records.load() >= 3000) return;
  const uint8_t* base = reinterpret_cast<const uint8_t*>(NbaGuestBase());
  const uint8_t* state = base + r3;
  const uint8_t* pose = base + r4;
  if (!Readable(state, 0x200) || !Readable(pose, 0x1000)) return;
  if (!f) {
    const std::string path = (NbaExeDir() / "anim_capture.bin").string();
    f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    REXLOG_INFO("anim capture: writing {}", path);
  }
  uint32_t clip = 0;
  std::memcpy(&clip, state + 72, 4);
  const uint32_t head[5] = {0x41434150u /*'PACA'*/, r3, r4, r5, clip};
  std::fwrite(head, 4, 5, f);
  std::fwrite(state, 1, 0x200, f);
  std::fwrite(pose, 1, 0x1000, f);
  if (records.fetch_add(1) + 1 == 3000) {
    std::fclose(f);
    REXLOG_INFO("anim capture: 3000 records written");
  }
}

}  // namespace

// ----------------------------------------------------------------- export
// NBAJAM_ANIM_EXPORT=1: the first time each clip is evaluated, evaluate every frame
// of it through the game's own sub_828F78D8 (on the same decoder object, on the
// game's thread) and write the frames to anim_export.bin beside the executable.
//
// Record: 'CLIP' u32, clip ptr, then the first 32 bytes of the runtime clip object
// ('VBR2' at +20, AnimId at +24), num_keys, rotations, vectors, floats, frame_bytes, then
// num_keys frames of frame_bytes each, as the game left them (big-endian floats:
// rotations as x y z w quaternions first). All little-endian except the copied bytes.
namespace {

constexpr uint32_t kEvaluate = 0x828F78D8;
constexpr uint32_t kFrameBytes = 0x800;
constexpr uint32_t kVbr2 = 0x56425232;
thread_local bool t_exporting = false;

bool ExportOn() {
  static const bool on = NbaEnvOn("NBAJAM_ANIM_EXPORT");
  return on;
}

uint32_t BE32(const uint8_t* p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
uint16_t BE16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }

void ExportClip(uint32_t r1, uint32_t state, uint32_t r13) {
  static std::mutex lock;
  static std::unordered_set<uint32_t> done;
  static FILE* f = nullptr;
  uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
  if (!Readable(base + state, 0x100)) return;
  const uint32_t clip = BE32(base + state + 72);
  if (!clip || !Readable(base + clip, 0x80)) return;
  const uint8_t* c = base + clip;
  if (BE32(c + 20) != kVbr2) return;   // runtime clip object: 'VBR2' at +20, AnimId at +24
  // Vbr2 fields: Rotations/Vectors/Floats at +78/+80/+82, NumKeys at +90 (file payload+0x6A)
  const uint32_t keys = BE16(c + 90), rot = BE16(c + 78), vec = BE16(c + 80), flo = BE16(c + 82);
  if (keys == 0 || keys > 4000) return;
  {
    std::lock_guard<std::mutex> g(lock);
    if (!done.insert(clip).second) return;
    if (!f) {
      const std::string path = (NbaExeDir() / "anim_export.bin").string();
      f = std::fopen(path.c_str(), "wb");
      if (!f) return;
      REXLOG_INFO("anim export: writing {}", path);
    }
  }
  PPCFunc* evaluate = rex::runtime::ResolveIndirectFunction(kEvaluate);
  if (!evaluate) return;
  std::vector<uint8_t> frames(size_t(keys) * kFrameBytes);
  t_exporting = true;
  // The game thread's FP control word is already set up (exceptions masked). A
  // zeroed fpscr would unmask them all: the first rounded result then traps
  // (C000008F). Start each call from the live word, and put it back after.
  PPCFPSCRRegister host_fp{};
  const uint32_t saved_csr = host_fp.getcsr();
  auto call = [&](uint32_t frame) {
    alignas(0x40) PPCContext ctx{};
    ctx.fpscr.csr = saved_csr;
    ctx.r1.u64 = (r1 - 0x400) & ~0xFull;   // free stack below the caller's frame
    ctx.r13.u64 = r13;
    ctx.r3.u64 = state;
    ctx.r4.u64 = frame;
    evaluate(ctx, base);
    return ctx.r3.u32;
  };
  for (uint32_t k = 0; k < keys; ++k) {
    // The decoder turns frames into rotations four at a time, and only when the
    // requested block differs from the one it last decoded. So before each group
    // of four, visit a frame in another block to make it decode afresh.
    if (k % 4 == 0 && keys > 8) {
      call(k >= 8 ? k - 8 : k + 8 < keys ? k + 8 : keys - 1);
    }
    const uint32_t out = call(k);
    if (out && Readable(base + out, kFrameBytes)) {
      std::memcpy(&frames[size_t(k) * kFrameBytes], base + out, kFrameBytes);
    }
  }
  host_fp.setcsr(saved_csr);
  t_exporting = false;
  std::lock_guard<std::mutex> g(lock);
  const uint32_t head[2] = {0x50494C43u /*'CLIP'*/, clip};
  std::fwrite(head, 4, 2, f);
  std::fwrite(c, 1, 32, f);
  const uint32_t meta[5] = {keys, rot, vec, flo, kFrameBytes};
  std::fwrite(meta, 4, 5, f);
  std::fwrite(frames.data(), 1, frames.size(), f);
  std::fflush(f);
  static int count = 0;
  if (++count % 25 == 0 || count <= 3) {
    REXLOG_INFO("anim export: {} clip(s) so far (last: {} frames, {} rotations)", count, keys, rot);
  }
}

}  // namespace

// ----------------------------------------------------------------- record
// NBAJAM_ANIM_RECORD=1: right after the game's own evaluate calls (in
// sub_82906C98 / sub_82906D98), keep each (clip, frame) pose the first time it is
// produced. The game decodes blocks ahead through its streaming, so what it
// evaluates itself is always valid - unlike calling the evaluator for arbitrary
// frames, which only sees blocks already cached. Written to anim_frames.bin:
// 'FRAM', AnimId, frame, num_keys, rotations, vectors, floats, byte count, bytes.
namespace {

bool RecordOn() {
  static const bool on = NbaEnvOn("NBAJAM_ANIM_RECORD");
  return on;
}

void Record(uint32_t state, uint32_t out, uint32_t field) {
  static std::mutex lock;
  static std::unordered_set<uint64_t> seen;
  static FILE* f = nullptr;
  static uint64_t bytes = 0;
  uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
  if (!out || !Readable(base + state, 0x100)) return;
  const uint32_t clip = BE32(base + state + 72);
  if (!clip || !Readable(base + clip, 0x80) || BE32(base + clip + 20) != kVbr2) return;
  const uint8_t* c = base + clip;
  const uint32_t frame = BE32(base + state + field);
  const uint32_t keys = BE16(c + 90), rot = BE16(c + 78), vec = BE16(c + 80), flo = BE16(c + 82);
  if (frame >= keys || keys > 4000) return;
  const uint32_t count = ((flo + 3) & ~3u) + (rot + vec) * 4;   // floats per frame
  const uint32_t nbytes = count * 4;
  if (!nbytes || nbytes > 0x4000 || !Readable(base + out, nbytes)) return;
  const uint32_t anim = BE32(c + 24);
  std::lock_guard<std::mutex> g(lock);
  if (bytes > (512ull << 20)) return;   // enough for every clip several times over
  if (!f) {
    const std::string path = (NbaExeDir() / "anim_frames.bin").string();
    f = std::fopen(path.c_str(), "ab");
    if (!f) return;
    REXLOG_INFO("anim record: appending to {}", path);
  }
  // The game evaluates once per block and then walks the pointer itself, so the
  // following frames of this 8-frame block sit right after this one. Keep those
  // too, while they look like real rotations (a unit first quaternion).
  const uint32_t block_end = (std::min)((frame | 7u) + 1u, keys);
  for (uint32_t k = frame; k < block_end; ++k) {
    const uint32_t at = out + (k - frame) * nbytes;
    if (!Readable(base + at, nbytes)) break;
    if (rot) {
      float q[4];
      for (int i = 0; i < 4; ++i) {
        const uint32_t w = BE32(base + at + 4 * i);
        std::memcpy(&q[i], &w, 4);
      }
      const float len = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
      if (!(len > 0.98f && len < 1.02f)) break;
    }
    if (!seen.insert(uint64_t(anim) << 32 | k).second) continue;
    const uint32_t head[8] = {0x4D415246u /*'FRAM'*/, anim, k, keys, rot, vec, flo, nbytes};
    std::fwrite(head, 4, 8, f);
    std::fwrite(base + at, 1, nbytes, f);
    bytes += 32 + nbytes;
    static uint32_t n = 0;
    if (++n % 2000 == 0) {
      std::fflush(f);
      REXLOG_INFO("anim record: {} frames kept", n);
    }
  }
}

}  // namespace

void NbaAnimRecordA(PPCRegister& r3, PPCRegister& r31) { if (RecordOn()) Record(r31.u32, r3.u32, 28); }
void NbaAnimRecordB(PPCRegister& r3, PPCRegister& r31) { if (RecordOn()) Record(r31.u32, r3.u32, 32); }
void NbaAnimRecordC(PPCRegister& r3, PPCRegister& r31) { if (RecordOn()) Record(r31.u32, r3.u32, 36); }
void NbaAnimRecordD(PPCRegister& r3, PPCRegister& r31) { if (RecordOn()) Record(r31.u32, r3.u32, 40); }

void NbaAnimExport(PPCRegister& r1, PPCRegister& r3, PPCRegister& r4, PPCRegister& r13) {
  (void)r4;
  if (!ExportOn() || t_exporting) return;
  ExportClip(r1.u32, r3.u32, r13.u32);
}

#define PROBE(i, addr)                                                               \
  void NbaAnimProbe_##addr(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5,         \
                           PPCRegister& r6, PPCRegister& r7) {                        \
    NbaAnimProbe(i, r3, r4, r5, r6, r7);                                              \
  }
PROBE(0, 828BE768)
PROBE(1, 828BEB48)
PROBE(2, 828BEDD0)
PROBE(3, 828BEF30)
PROBE(4, 828BF138)
PROBE(5, 828BF2A8)
PROBE(6, 828BF418)
PROBE(7, 828BF720)
void NbaAnimProbe_828BF970(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5, PPCRegister& r6,
                           PPCRegister& r7) {
  if (CaptureOn()) Capture(r3.u32, r4.u32, r5.u32);
  NbaAnimProbe(8, r3, r4, r5, r6, r7);
}
PROBE(9, 828BF0A8)
