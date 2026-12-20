// NBA JAM: On Fire Edition - animation codec probe (diagnostic, NBAJAM_ANIM_PROBE=1)
//
// Counts calls to the functions next to the VBR2 animation codec's type function
// (sub_828BE758 returns 'VBR2') and logs the first few calls' arguments, to tell
// which run every frame and what they are given. Off unless the variable is set.

#include "anim_probe.h"
#include "body_scale.h"
#include "game_tweaks.h"

#include "guest_base.h"
#include "host.h"

#include <rex/logging.h>
#include "live_pose.h"
#include "dunk_clips.h"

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
#include <unordered_map>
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

void ExportClip(uint32_t r1, uint32_t state, uint32_t r13, bool force = false) {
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
    if (done.count(clip) && !force) return;   // marked only after a successful export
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
  // The decoder's block cache sits inline at state+132: count at +16, up to eight
  // block numbers at +20, entry pointers at +52. An entry keeps its block number at
  // +20, its decode state at +44 (2 = decoded; sub_822FEAF0 only asks for a decode
  // when it isn't), +40 must be 0 for that check, and the frames start at +64.
  // Only blocks listed there get decoded, which is why asking for any frame of the
  // clip is not enough. So borrow slot 0 for each block in turn, then give it back
  // with the marker cleared so the game decodes its own block again on next use.
  const uint32_t cache = state + 132;
  auto put32 = [&](uint32_t a, uint32_t v) {
    const uint32_t s = __builtin_bswap32(v);
    std::memcpy(base + a, &s, 4);
  };
  const uint32_t nslots = BE32(base + cache + 16);
  const uint32_t entry = nslots ? BE32(base + cache + 52) : 0;
  if (!entry || !Readable(base + entry, 0x40)) {
    t_exporting = false;
    return;   // no cache entry yet (made on first use) - try again next time
  }
  {
    static int logged = 0;
    if (logged < 12) {
      ++logged;
      REXLOG_INFO("anim export: clip 0x{:08X} data(+104) 0x{:08X} | state +68 0x{:08X} +96 0x{:08X} "
                  "+100 0x{:08X} +108 0x{:08X} +112 0x{:08X} | rot {} vec {} keys {}",
                  clip, BE32(c + 104), BE32(base + state + 68), BE32(base + state + 96),
                  BE32(base + state + 100), BE32(base + state + 108), BE32(base + state + 112), rot, vec, keys);
    }
  }
  const uint32_t saved_key = BE32(base + cache + 20);
  const uint32_t saved_entry_key = BE32(base + entry + 20);
  for (uint32_t block = 0; block * 8 < keys; ++block) {
    put32(cache + 20, block);
    put32(entry + 20, block);
    put32(entry + 40, 0);
    put32(entry + 44, 0);
    for (uint32_t k = block * 8; k < keys && k < block * 8 + 8; ++k) {
      const uint32_t out = call(k);
      if (out && Readable(base + out, kFrameBytes)) {
        std::memcpy(&frames[size_t(k) * kFrameBytes], base + out, kFrameBytes);
      }
    }
  }
  put32(cache + 20, saved_key);
  put32(entry + 20, saved_entry_key);
  put32(entry + 40, 0);
  put32(entry + 44, 0);
  host_fp.setcsr(saved_csr);
  t_exporting = false;
  std::lock_guard<std::mutex> g(lock);
  done.insert(clip);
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

// ----------------------------------------------------------------- replace
// Clips listed in anim_replace.bin (next to the exe; made by the editor's Animations tab or
// ant/scripts/bvh_to_anim.py) play those frames instead of their own.
// Same place as the recorder: right after the game evaluates a block, before it
// reads it, overwrite the block's frames in place. Records: 'REPL', AnimId, keys,
// bytes per frame (all little-endian u32), then keys frames in the game's layout
// (the clip's animated channels: big-endian quaternions, then vectors, 16 bytes each).
namespace {

struct Replacement {
  uint32_t keys = 0, nbytes = 0;
  std::vector<uint8_t> frames;
};

const std::unordered_map<uint32_t, Replacement>& Replacements() {
  static const std::unordered_map<uint32_t, Replacement> table = [] {
    std::unordered_map<uint32_t, Replacement> t;
    // on when anim_replace.bin is there (the editor's Animations tab writes it), or
    // NBAJAM_ANIM_REPLACE=1; NBAJAM_ANIM_REPLACE=0 turns it off
    if (NbaEnv("NBAJAM_ANIM_REPLACE") == "0") return t;
    const std::string path = (NbaExeDir() / "anim_replace.bin").string();
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
      if (NbaEnvOn("NBAJAM_ANIM_REPLACE")) REXLOG_WARN("anim replace: {} not found", path);
      return t;
    }
    uint32_t head[4];
    while (std::fread(head, 4, 4, f) == 4 && head[0] == 0x4C504552u /*'REPL'*/) {
      Replacement r;
      r.keys = head[2];
      r.nbytes = head[3];
      if (!r.keys || r.keys > 4000 || !r.nbytes || r.nbytes > 0x4000) break;
      r.frames.resize(size_t(r.keys) * r.nbytes);
      if (std::fread(r.frames.data(), 1, r.frames.size(), f) != r.frames.size()) break;
      t[head[1]] = std::move(r);
    }
    std::fclose(f);
    REXLOG_INFO("anim replace: {} clip(s) from {}", t.size(), path);
    return t;
  }();
  return table;
}

void Replace(uint32_t state, uint32_t out, uint32_t field) {
  const auto& table = Replacements();
  if (table.empty() || !out) return;
  uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
  if (!Readable(base + state, 0x100)) return;
  const uint32_t clip = BE32(base + state + 72);
  if (!clip || !Readable(base + clip, 0x80) || BE32(base + clip + 20) != kVbr2) return;
  const uint8_t* c = base + clip;
  const auto it = table.find(BE32(c + 24));
  if (it == table.end()) return;
  const Replacement& r = it->second;
  const uint32_t frame = BE32(base + state + field);
  const uint32_t keys = BE16(c + 90), rot = BE16(c + 78), vec = BE16(c + 80), flo = BE16(c + 82);
  const uint32_t nbytes = (((flo + 3) & ~3u) + (rot + vec) * 4) * 4;
  if (keys != r.keys || nbytes != r.nbytes || frame >= keys) {
    static int warned = 0;
    if (warned++ < 5) {
      REXLOG_WARN("anim replace: clip 0x{:08X} has {} keys x {} bytes, file has {} x {} - skipped",
                  BE32(c + 24), keys, nbytes, r.keys, r.nbytes);
    }
    return;
  }
  // the evaluated frame and the rest of its 8-frame block, which the game walks to
  const uint32_t block_end = (std::min)((frame | 7u) + 1u, keys);
  for (uint32_t k = frame; k < block_end; ++k) {
    const uint32_t at = out + (k - frame) * nbytes;
    if (!Readable(base + at, nbytes)) break;
    std::memcpy(base + at, &r.frames[size_t(k) * nbytes], nbytes);
  }
  static std::atomic<uint32_t> hits{0};
  const uint32_t n = ++hits;
  if (n <= 3 || n % 500 == 0) REXLOG_INFO("anim replace: {} block(s) replaced (clip 0x{:08X})", n, BE32(c + 24));
}

// Dunks: whenever one of the game's dunk / alley-oop clips is evaluated, whose and when (the
// dunk cam's trigger). Each clip pointer's AnimId is read once (checked readable) and kept.
std::mutex g_dunk_lock;
uint32_t g_dunk_skeleton = 0;
int g_dunk_kind = 0;
const char* g_dunk_name = "";
uint64_t g_dunk_ms = 0;
std::atomic<uint32_t> g_dunk_count{0};

const NbaDunkClip* DunkClipOf(uint32_t anim) {
  static const std::unordered_map<uint32_t, const NbaDunkClip*> by_id = [] {
    std::unordered_map<uint32_t, const NbaDunkClip*> m;
    for (const NbaDunkClip& c : kNbaDunkClips) m[c.id] = &c;
    return m;
  }();
  const auto it = by_id.find(anim);
  return it == by_id.end() ? nullptr : it->second;
}

void WatchDunk(uint32_t state) {
  static std::unordered_map<uint32_t, uint32_t> anim_of;   // clip pointer -> AnimId (0: not a clip); game thread
  static uint32_t logged_clip = 0;
  uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
  if (!state || state >= 0xC0000000u) return;
  const uint32_t clip = BE32(base + state + 72);
  if (!clip || clip >= 0xC0000000u) return;
  auto it = anim_of.find(clip);
  if (it == anim_of.end()) {
    uint32_t anim = 0;
    if (Readable(base + clip, 0x80) && BE32(base + clip + 20) == kVbr2) anim = BE32(base + clip + 24);
    if (anim_of.size() > 4096) anim_of.clear();
    it = anim_of.emplace(clip, anim).first;
  }
  const NbaDunkClip* d = it->second ? DunkClipOf(it->second) : nullptr;
  if (!d) return;
  const uint32_t who = NbaLivePosing();
  {
    std::lock_guard<std::mutex> g(g_dunk_lock);
    if (NbaNowMs() - g_dunk_ms > 1500) g_dunk_count.fetch_add(1);   // a new dunk, not the same one going on
    g_dunk_skeleton = who;
    g_dunk_kind = d->kind;
    g_dunk_name = d->name;
    g_dunk_ms = NbaNowMs();
  }
  if (clip != logged_clip) {
    logged_clip = clip;
    REXLOG_INFO("dunk watch: {} ({}) on skeleton {:08X}", d->name, d->kind == 1 ? "dunk" : "alley-oop", who);
  }
}

void AfterEvaluate(uint32_t state, uint32_t out, uint32_t field) {
  WatchDunk(state);
  Replace(state, out, field);              // first, so the recorder sees what the game plays
  if (RecordOn()) Record(state, out, field);
}

}  // namespace

void NbaAnimRecordA(PPCRegister& r3, PPCRegister& r31) { AfterEvaluate(r31.u32, r3.u32, 28); }
void NbaAnimRecordB(PPCRegister& r3, PPCRegister& r31) { AfterEvaluate(r31.u32, r3.u32, 32); }
void NbaAnimRecordC(PPCRegister& r3, PPCRegister& r31) { AfterEvaluate(r31.u32, r3.u32, 36); }
void NbaAnimRecordD(PPCRegister& r3, PPCRegister& r31) { AfterEvaluate(r31.u32, r3.u32, 40); }

// --- every clip: point a playing decoder at clips of the same shape, in turn ---
namespace {

constexpr uint32_t kClipClass = 0x8216B16C;   // vtable of a runtime VBR2 clip object

uint16_t Field16(const uint8_t* c, uint32_t off) { return BE16(c + off); }

// What sub_828D8E08 (decoder set-up) derives from the clip, for the decoder at d.
void AttachDecoder(uint8_t* base, uint32_t d, uint32_t clip) {
  auto put32 = [&](uint32_t a, uint32_t v) {
    const uint32_t s = __builtin_bswap32(v);
    std::memcpy(base + a, &s, 4);
  };
  const uint8_t* c = base + clip;
  const uint32_t comp = (Field16(c, 76) & 0x10) ? 3 : 4;
  const uint32_t rot = Field16(c, 78), vec = Field16(c, 80), flo = Field16(c, 82);
  const uint32_t crot = Field16(c, 84), cvec = Field16(c, 86), cflo = Field16(c, 88);
  const uint32_t keys = Field16(c, 90), ktime = Field16(c, 92), cmap = Field16(c, 94);
  const uint32_t cpal = Field16(c, 96), voff = Field16(c, 98), foff = Field16(c, 100);
  const uint32_t d44 = rot * comp + vec * 3 + flo;
  const uint32_t d48 = crot * 4 + cvec * 3 + cflo;
  const uint32_t nblocks = (keys + 7) >> 3;
  const uint32_t r9 = (0u - (ktime - nblocks * 2 + cmap + d48)) & 3;
  const uint32_t d52 = foff + voff + d44 * 4 + ktime + cmap + d48 + r9;
  const uint32_t data = BE32(c + 104);
  put32(d + 72, clip);
  put32(d + 56, comp);
  put32(d + 44, d44);
  put32(d + 48, d48);
  put32(d + 52, d52);
  put32(d + 80, data);
  put32(clip + 108, data + cpal * 4);                 // the block-size table
  const uint32_t d84 = data + cpal * 4 + nblocks * 2;
  const uint32_t d88 = d84 + ktime;
  const uint32_t d92 = d88 + d48;
  const uint32_t d96 = d92 + cmap + r9;
  const uint32_t d104 = d96 + d44 * 4;
  put32(d + 84, d84);
  put32(d + 88, d88);
  put32(d + 92, d92);
  put32(d + 96, d96);
  put32(d + 104, d104);
  put32(d + 108, d104 + voff);
  put32(d + 100, BE32(c + 112) + d52);
}

std::vector<uint32_t> AllClips(uint8_t* base) {
  std::vector<uint32_t> out;
  for (uint32_t page = 0xB0000000u; page < 0xC0000000u; page += 0x10000) {
    if (!Readable(base + page, 0x10000)) continue;
    for (uint32_t a = page; a < page + 0x10000 - 0x80; a += 16) {
      if (BE32(base + a) == kClipClass && BE32(base + a + 20) == kVbr2) out.push_back(a);
    }
  }
  return out;
}

}  // namespace

void NbaAnimExport(PPCRegister& r1, PPCRegister& r3, PPCRegister& r4, PPCRegister& r13) {
  (void)r4;
  if (!ExportOn() || t_exporting) return;
  ExportClip(r1.u32, r3.u32, r13.u32);
  // NBAJAM_ANIM_EXPORT=all: once, from a decoder playing a full-body clip with no
  // constant channels (the largest frame layout), export every other clip through
  // it: partial ones (animated + constant channels) and the small hoop/ball rigs
  // too. Clips already exported while playing are written again this way, so the
  // swap can be checked against them.
  static const bool all = NbaEnv("NBAJAM_ANIM_EXPORT") == "all";
  static bool ran = false;
  if (!all || ran) return;
  uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
  const uint32_t d = r3.u32;
  const uint32_t own = BE32(base + d + 72);
  if (!own || !Readable(base + own, 0x80) || BE32(base + own + 20) != kVbr2) return;
  const uint8_t* oc = base + own;
  auto shape = [&](const uint8_t* c) {
    return uint64_t(Field16(c, 76) & 0x10) << 48 | uint64_t(Field16(c, 78)) << 32 |
           uint64_t(Field16(c, 80)) << 16 | Field16(c, 82);
  };
  if (Field16(oc, 78) != 66 || Field16(oc, 84) || Field16(oc, 86) || Field16(oc, 88)) return;
  if (!BE32(base + d + 132 + 52)) return;   // its cache entry exists once it has played
  ran = true;
  std::vector<uint8_t> saved(base + d, base + d + 0x200);
  const std::vector<uint32_t> clips = AllClips(base);
  int exported = 0;
  for (uint32_t clip : clips) {
    const uint8_t* c = base + clip;
    if (clip == own || Field16(c, 90) == 0) continue;
    (void)shape;
    const uint32_t saved108 = BE32(c + 108);
    AttachDecoder(base, d, clip);
    ExportClip(r1.u32, d, r13.u32, true);
    // keep the block-size table pointer the set-up would have made; it only
    // depends on the clip, and the game computes the same value when it plays it
    (void)saved108;
    ++exported;
  }
  std::memcpy(base + d, saved.data(), saved.size());   // the decoder as it was
  {
    // and make its cached block decode again, from its own clip
    const uint32_t entry = BE32(base + d + 132 + 52);
    const uint32_t z = 0;
    std::memcpy(base + entry + 40, &z, 4);
    std::memcpy(base + entry + 44, &z, 4);
  }
  REXLOG_INFO("anim export: all-clips pass exported {} clip(s) ({} clip objects found)",
              exported, clips.size());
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

// NBAJAM_RIG_DUMP=1: log every default value the rig set-up stores (sub_82307BF0(this, index,
// name, value in v1)): which slot of the defaults array (this+64, 16 bytes each) holds which
// DOF. Written to rig_dump.txt beside the exe.
void NbaRigDefault(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5) {
  uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
  char name[96] = {0};
  if (r5.u32 && Readable(base + r5.u32, 1)) {
    for (int i = 0; i < 95 && Readable(base + r5.u32 + i, 1); ++i) {
      name[i] = char(base[r5.u32 + i]);
      if (!name[i]) break;
    }
  }
  NbaBodyRecord(r3.u32, r4.u32, name);   // body-part scaling (F10 panel)
  NbaHoopRigStore(r3.u32, r4.u32, name);   // rim height (F10 GAME page)
  static const bool on = NbaEnvOn("NBAJAM_RIG_DUMP");
  if (!on) return;
  static std::mutex lock;
  static FILE* f = nullptr;
  std::lock_guard<std::mutex> g(lock);
  if (!f) {
    f = std::fopen((NbaExeDir() / "rig_dump.txt").string().c_str(), "w");
    if (!f) return;
  }
  std::fprintf(f, "this=%08X index=%u name=%s\n", r3.u32, r4.u32, name);
  std::fflush(f);
}

bool NbaDunkClipPlaying(uint64_t within_ms, uint32_t* skeleton, int* kind, const char** name) {
  std::lock_guard<std::mutex> g(g_dunk_lock);
  if (!g_dunk_ms || NbaNowMs() - g_dunk_ms > within_ms) return false;
  if (skeleton) *skeleton = g_dunk_skeleton;
  if (kind) *kind = g_dunk_kind;
  if (name) *name = g_dunk_name;
  return true;
}

uint32_t NbaDunkCount() { return g_dunk_count.load(); }
