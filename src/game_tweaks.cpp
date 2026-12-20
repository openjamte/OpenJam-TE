// NBA JAM: On Fire Edition - live match settings for the F10 panel's GAME page.
//
// Turbo. The meter the HUD shows (PLAYER_TURBO_METER, 0-100, in the match's keyed store) is only
// published: the game keeps each player's real meter as a float, 0 to the rule
// PlayerTurbo_MaxValue (300 stock), in one of its per-player value records (vtable 0x82027A7C at
// +0x14 and +0x20, the value at +0). Which record is whose isn't marked, so: at match start
// every such record is listed; when a player with unlimited turbo first publishes less than 100,
// the records then holding max * value / 100 are his candidates, narrowed on each later publish
// until one is left; from then on it's kept at the maximum. (Found by searching memory while the
// store's setter ran - NBAJAM_TURBO_FIND - and holding the survivors: only this one stopped the
// drain.)
//
// NBAJAM_TURBO_TEST="23" (tests): unlimited turbo for those match slots, meters logged every 2 s.

#include "game_tweaks.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <map>
#include <sstream>
#include <cmath>
#include <mutex>
#include <cstdio>
#include <cstring>
#include <vector>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <thread>

#include <imgui.h>

#include <rex/logging.h>

#include "guest_base.h"
#include "host.h"
#include "settings.h"
#include "stat_store.h"
#include "player_swap.h"

namespace {

constexpr int kSlots = 4;
std::atomic<bool> g_unlimited[kSlots];
std::atomic<bool> g_started{false};

uint8_t* Base() { return reinterpret_cast<uint8_t*>(NbaGuestBase()); }
uint32_t Load32(uint32_t a) {
  uint32_t v;
  std::memcpy(&v, Base() + a, 4);
  return __builtin_bswap32(v);
}
void Store32(uint32_t a, uint32_t v) {
  v = __builtin_bswap32(v);
  std::memcpy(Base() + a, &v, 4);
}
float LoadF(uint32_t a) {
  const uint32_t v = Load32(a);
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}
void StoreF(uint32_t a, float f) {
  uint32_t v;
  std::memcpy(&v, &f, 4);
  Store32(a, v);
}

std::vector<struct Region> Committed();

// ---- the turbo records
constexpr uint32_t kValueVtable = 0x82027A7Cu;
std::mutex g_turbo_lock;
std::vector<uint32_t> g_records;            // every per-player value record this match
uint32_t g_records_entry = 0;               // the store entry they were listed for (a new match: a new entry)
uint32_t g_rec[kSlots] = {};                // each slot's turbo record, once known
std::vector<uint32_t> g_cands[kSlots];      // while narrowing
std::atomic<bool> g_relist{false};          // the hook found nothing: list the records again

bool IsRecord(uint32_t a) { return Load32(a + 0x14) == kValueVtable && Load32(a + 0x20) == kValueVtable; }

float TurboMax() {
  int32_t v = 0;
  if (NbaStatRuleInt("PlayerTurbo_MaxValue", &v) && v > 0) return float(v);
  return 300.0f;
}

void ListRecords(bool fresh);
}  // namespace
void NbaGameTick();
namespace {

void Worker() {
  bool log = false;
  {
    const std::string t = NbaEnv("NBAJAM_TURBO_TEST");
    for (char c : t)
      if (c >= '0' && c < '0' + kSlots) { g_unlimited[c - '0'] = true; log = true; }
  }
  uint64_t logged = 0;
  for (;;) {
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    // a new match (the store entry moved): list the records again
    const uint32_t entry = NbaStatEntry("PLAYER_TURBO_METER");
    bool any = false;
    for (int id = 0; id < kSlots; ++id) any = any || g_unlimited[id];
    static uint64_t listed_at = 0;
    NbaGameTick();
    size_t have = 0;
    {
      std::lock_guard<std::mutex> g(g_turbo_lock);
      have = g_records.size();
    }
    // (the records appear a little after the store does: list again until there are four)
    if (entry && any &&
        (entry != g_records_entry || ((g_relist.load() || have < kSlots) && NbaNowMs() - listed_at > 1500))) {
      g_relist = false;
      ListRecords(entry != g_records_entry);
      listed_at = NbaNowMs();
    }
    {
      std::lock_guard<std::mutex> g(g_turbo_lock);
      const float full = TurboMax();
      for (int id = 0; id < kSlots; ++id) {
        if (!g_rec[id]) continue;
        if (!IsRecord(g_rec[id])) { g_rec[id] = 0; continue; }
        if (g_unlimited[id] && LoadF(g_rec[id]) < full) StoreF(g_rec[id], full);
      }
    }
    if (log && NbaNowMs() - logged > 2000) {
      logged = NbaNowMs();
      std::string s;
      for (int id = 0; id < kSlots; ++id) {
        uint32_t v = 0;
        s += NbaStatGetInt("PLAYER_TURBO_METER", id, &v) ? " " + std::to_string(int32_t(v)) : " ?";
      }
      REXLOG_INFO("game tweaks: turbo meters{} (records {} {} {} {})", s, g_rec[0], g_rec[1], g_rec[2], g_rec[3]);
    }
  }
}

struct Region { uint32_t lo, hi; };
std::vector<Region> Committed() {
  std::vector<Region> out;
  uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
  for (uint64_t a = 0x00010000ull; a < 0x100000000ull;) {
    MEMORY_BASIC_INFORMATION mi{};
    if (!VirtualQuery(base + a, &mi, sizeof(mi))) break;
    const uint64_t end = uint64_t(reinterpret_cast<uint8_t*>(mi.BaseAddress) - base) + mi.RegionSize;
    if (mi.State == MEM_COMMIT && (mi.Protect & (PAGE_READWRITE | PAGE_READONLY | PAGE_EXECUTE_READWRITE)) &&
        !(mi.Protect & PAGE_GUARD))
      out.push_back({uint32_t(a), uint32_t(std::min<uint64_t>(end, 0xFFFFFFFFull))});
    a = end > a ? end : a + 0x1000;
  }
  return out;
}

float ReadF(uint32_t a) { return LoadF(a); }

void ListRecords(bool fresh) {
  const uint64_t t = NbaNowMs();
  std::vector<uint32_t> found;
  for (const Region& r : Committed()) {
    if (r.lo < 0x40000000u || r.lo >= 0xC0000000u || (r.lo >= 0x70000000u && r.lo < 0x80000000u)) continue;
    const uint32_t hi = std::min<uint32_t>(r.hi, 0xC0000000u);
    for (uint64_t a = r.lo; a + 0x24 <= hi; a += 4)
      if (Load32(uint32_t(a) + 0x14) == kValueVtable && Load32(uint32_t(a) + 0x20) == kValueVtable)
        found.push_back(uint32_t(a));
  }
  std::lock_guard<std::mutex> g(g_turbo_lock);
  g_records.swap(found);
  g_records_entry = NbaStatEntry("PLAYER_TURBO_METER");
  for (int id = 0; id < kSlots; ++id) {   // a new match forgets them; a re-list keeps the ones still there
    if (fresh || (g_rec[id] && !IsRecord(g_rec[id]))) g_rec[id] = 0;
    g_cands[id].clear();
  }
  REXLOG_INFO("turbo: {} value records listed ({} ms)", g_records.size(), NbaNowMs() - t);
}

// ---- research: NBAJAM_TURBO_FIND=slot. Called by the store's setter (game thread, so the game
// is paused while we look) with each new meter value for that slot: when it first drops to
// 70, 40 and 15, every word in memory holding that value (int, float v, float v/100, within one
// step) is kept; the places that held it all three times are logged.
std::vector<uint32_t> g_find;
int g_find_stage = 0;

bool Holds(uint8_t* base, uint32_t a, int v) {
  uint32_t w;
  std::memcpy(&w, base + a, 4);
  w = __builtin_bswap32(w);
  float f;
  std::memcpy(&f, &w, 4);
  return (f >= 3.0f * v - 3.0f && f <= 3.0f * v + 3.0f) || w == uint32_t(3 * v);   // the meter runs 0-300 (PlayerTurbo_MaxValue)
}

}  // namespace

void NbaTurboFindStep(int slot, int value) {
  static const int want = NbaEnv("NBAJAM_TURBO_FIND").empty() ? -1 : std::atoi(NbaEnv("NBAJAM_TURBO_FIND").c_str());
  if (slot != want) return;
  if (g_find_stage >= 3) {   // afterwards: the values published while the find is held at 100
    static uint64_t last = 0;
    if (NbaNowMs() - last > 400) { last = NbaNowMs(); REXLOG_INFO("turbo find: published {}", value); }
    return;
  }
  static const int marks[3] = {75, 55, 35};
  if (value > marks[g_find_stage] || value < marks[g_find_stage] - 5) return;
  uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
  const uint64_t t = NbaNowMs();
  if (g_find_stage == 0) {
    for (const Region& r : Committed())
      for (uint64_t a = r.lo; a + 4 <= r.hi; a += 4)
        if (Holds(base, uint32_t(a), value)) g_find.push_back(uint32_t(a));
  } else {
    std::vector<uint32_t> keep;
    for (uint32_t a : g_find)
      if (Holds(base, a, value)) keep.push_back(a);
    g_find.swap(keep);
  }
  REXLOG_INFO("turbo find: stage {} value {}: {} places ({} ms)", g_find_stage, value, g_find.size(), NbaNowMs() - t);
  if (++g_find_stage == 3) {
    std::vector<uint32_t> heap;
    for (size_t i = 0; i < g_find.size() && i < 100; ++i) {
      uint32_t w;
      std::memcpy(&w, base + g_find[i], 4);
      REXLOG_INFO("turbo find: 0x{:08X} = 0x{:08X}", g_find[i], __builtin_bswap32(w));
      if (g_find[i] < 0x70000000u || (g_find[i] >= 0x80000000u && g_find[i] < 0xC0000000u)) {
        heap.push_back(g_find[i]);
        std::string words;
        for (uint32_t a = g_find[i] - 0x100; a < g_find[i] + 0x40; a += 4) {
          std::memcpy(&w, base + a, 4);
          char b[16];
          std::snprintf(b, sizeof(b), "%s%08X", a == g_find[i] ? " [" : " ", __builtin_bswap32(w));
          words += b;
        }
        REXLOG_INFO("turbo find: around 0x{:08X}:{}", g_find[i], words);
      }
    }
    {   // NBAJAM_TURBO_HOLD_ONLY=n: hold only the n-th of them
      const std::string only = NbaEnv("NBAJAM_TURBO_HOLD_ONLY");
      if (!only.empty()) {
        const size_t k = size_t(std::atoi(only.c_str()));
        std::vector<uint32_t> one;
        if (k < heap.size()) one.push_back(heap[k]);
        heap.swap(one);
        if (!heap.empty()) REXLOG_INFO("turbo find: holding only 0x{:08X}", heap[0]);
      }
    }
    std::thread([heap, base] {   // hold them full for 25 s
      const uint32_t full = __builtin_bswap32(0x43960000u);   // 300.0f
      const uint64_t t0 = NbaNowMs();
      while (NbaNowMs() - t0 < 25000) {
        for (uint32_t a : heap) std::memcpy(base + a, &full, 4);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      REXLOG_INFO("turbo find: hold over");
    }).detach();
  }
}

namespace {

// ---- rubber banding: the ShotTuner's score-gap curves. In the file a Bezier over the score gap
// (-10..+10) giving a shot-chance change between AxisY_Min / AxisY_Max (+-0.1); the match copies
// each into a heap object P with the axes at P+20 / P+28 (x) and P+36 / P+44 (y). Found by those
// four floats.
std::vector<uint32_t> FindCurves() {
  std::vector<uint32_t> out;
  auto is = [](float f, float want) { return std::fabs(std::fabs(f) - want) < want * 0.001f; };
  for (const Region& r : Committed()) {
    if (r.lo < 0x40000000u || r.lo >= 0xC0000000u || (r.lo >= 0x70000000u && r.lo < 0x80000000u)) continue;
    const uint32_t hi = std::min<uint32_t>(r.hi, 0xC0000000u);
    for (uint64_t a = r.lo; a + 48 <= hi; a += 4) {
      const uint32_t p = uint32_t(a);
      if (Load32(p + 20) != 0xC1200000u) continue;   // -10.0f, the gap axis' start
      if (!is(LoadF(p + 28), 10.0f)) continue;
      const float y0 = LoadF(p + 36), y1 = LoadF(p + 44);
      if (y0 != y0 || y1 != y1 || std::fabs(y0) > 2.0f || std::fabs(y1) > 2.0f || y0 == y1) continue;
      out.push_back(p);
    }
  }
  return out;
}

// ---- the ball's size: its mesh (every ball style has the same one, ge_ball_big.ast *_BALL_GEO:
// 736 vertices of 20 bytes, position as four half floats at +0, radius 0.452) is found in memory
// by its first vertices, and the positions scaled. Kept: each copy's own vertex bytes.
constexpr int kBallVerts = 736, kBallStride = 20;
const uint8_t kBallHead[24] = {0x37, 0x31, 0x2a, 0xa8, 0x05, 0x5d, 0x00, 0x00, 0x3b, 0xe8, 0x30, 0xde,
                               0x80, 0x00, 0x00, 0x00, 0x3b, 0xe5, 0x2c, 0x34, 0x37, 0x20, 0x2c, 0xc8};
std::mutex g_ball_lock;
std::map<uint32_t, std::vector<uint8_t>> g_ball_meshes;   // copy -> its original bytes

float HalfToFloat(uint16_t h) {
  const uint32_t sign = uint32_t(h & 0x8000) << 16, exp = (h >> 10) & 0x1F, man = h & 0x3FF;
  uint32_t f;
  if (exp == 0) {
    if (!man) f = sign;
    else { int e = -1; uint32_t m = man; do { ++e; m <<= 1; } while (!(m & 0x400)); f = sign | uint32_t(127 - 15 - e) << 23 | (m & 0x3FF) << 13; }
  } else if (exp == 31) f = sign | 0x7F800000u | man << 13;
  else f = sign | (exp + 112) << 23 | man << 13;
  float out;
  std::memcpy(&out, &f, 4);
  return out;
}
uint16_t FloatToHalf(float x) {
  uint32_t f;
  std::memcpy(&f, &x, 4);
  const uint32_t sign = (f >> 16) & 0x8000;
  int exp = int((f >> 23) & 0xFF) - 127 + 15;
  uint32_t man = f & 0x7FFFFF;
  if (exp <= 0) return uint16_t(sign);
  if (exp >= 31) return uint16_t(sign | 0x7BFF);
  uint16_t h = uint16_t(sign | uint32_t(exp) << 10 | man >> 13);
  if (man & 0x1000) ++h;   // round
  return h;
}

int BallFind() {   // with g_ball_lock held
  uint8_t* base = Base();
  int found = 0;
  for (const Region& r : Committed()) {
    if (r.lo >= 0xC0000000u) continue;   // (mirrors)
    for (uint64_t a = r.lo; a + kBallVerts * kBallStride <= r.hi; a += 4)
      if (base[a] == kBallHead[0] && std::memcmp(base + a, kBallHead, sizeof(kBallHead)) == 0 &&
          !g_ball_meshes.count(uint32_t(a))) {
        g_ball_meshes[uint32_t(a)] = std::vector<uint8_t>(base + a, base + a + kBallVerts * kBallStride);
        ++found;
      }
  }
  return found;
}

void BallScale(float k) {   // with g_ball_lock held
  uint8_t* base = Base();
  for (const auto& [a, orig] : g_ball_meshes) {
    for (int v = 0; v < kBallVerts; ++v)
      for (int c = 0; c < 3; ++c) {
        const size_t o = size_t(v) * kBallStride + size_t(c) * 2;
        const uint16_t h = uint16_t(orig[o] << 8 | orig[o + 1]);
        const uint16_t n = k == 1.0f ? h : FloatToHalf(HalfToFloat(h) * k);
        base[a + o] = uint8_t(n >> 8);
        base[a + o + 1] = uint8_t(n);
      }
  }
}

std::atomic<float> g_ball_size{1.0f};   // what the panel asks for
float g_ball_applied = 1.0f;              // g_ball_lock: what the kept copies hold now

// A kept copy still holds what we last wrote to its first vertex (else the game reused the memory).
bool BallStillThere(uint32_t a, const std::vector<uint8_t>& orig) {
  uint8_t* base = Base();
  for (int c = 0; c < 3; ++c) {
    const uint16_t h = uint16_t(orig[size_t(c) * 2] << 8 | orig[size_t(c) * 2 + 1]);
    const uint16_t n = g_ball_applied == 1.0f ? h : FloatToHalf(HalfToFloat(h) * g_ball_applied);
    if (base[a + size_t(c) * 2] != uint8_t(n >> 8) || base[a + size_t(c) * 2 + 1] != uint8_t(n)) return false;
  }
  return true;
}

std::atomic<float> g_ball_anim{0.0f};   // the FUN page's animation (0 = not animating)

void BallTick(bool new_match) {
  const float anim = g_ball_anim.load();
  const float want = anim > 0.0f ? anim : g_ball_size.load();
  std::lock_guard<std::mutex> g(g_ball_lock);
  static uint64_t looked = 0;
  if (want == 1.0f && g_ball_applied == 1.0f) return;   // nothing of ours anywhere
  for (auto it = g_ball_meshes.begin(); it != g_ball_meshes.end();)
    it = BallStillThere(it->first, it->second) ? std::next(it) : g_ball_meshes.erase(it);
  if ((new_match || g_ball_meshes.empty()) && NbaNowMs() - looked > 3000) {
    looked = NbaNowMs();
    const float was = g_ball_applied;
    g_ball_applied = 1.0f;   // new finds hold the game's own size
    BallScale(1.0f);         // (kept ones back to theirs, so all agree)
    const int n = BallFind();
    if (n) REXLOG_INFO("ball size: {} new mesh copy(ies), {} in all", n, g_ball_meshes.size());
    (void)was;
  }
  if (g_ball_applied != want) {
    BallScale(want);
    g_ball_applied = want;
  }
}

// ---- research: NBAJAM_KEYS_FIND="ms|every_ms|keys file": which of many 8-byte keys (lines
// "label hexhexhex...", 16 hex digits) are in guest memory, in one pass; logs the labels found.
// Used to tell which piece of main_stream.mus the music is playing (its audio is in memory).
void FindKeys(const std::string& spec) {
  const size_t a = spec.find('|'), b = spec.find('|', a + 1);
  if (a == std::string::npos || b == std::string::npos) return;
  const uint64_t ms = std::strtoull(spec.c_str(), nullptr, 10), every = std::strtoull(spec.c_str() + a + 1, nullptr, 10);
  std::map<uint64_t, std::string> keys;
  {
    FILE* f = std::fopen(spec.substr(b + 1).c_str(), "r");
    if (!f) { REXLOG_WARN("find keys: no file"); return; }
    char label[64], hex[64];
    while (std::fscanf(f, "%63s %63s", label, hex) == 2) keys[std::strtoull(hex, nullptr, 16)] = label;
    std::fclose(f);
  }
  const uint64_t t0 = NbaNowMs();
  for (int round = 0; round < 20; ++round) {
    while (NbaNowMs() - t0 < ms + round * every) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
    std::map<std::string, int> found;
    for (const Region& r : Committed()) {
      if (r.lo >= 0xC0000000u) continue;
      for (uint64_t x = r.lo; x + 8 <= r.hi; x += 4) {
        uint64_t v;
        std::memcpy(&v, base + x, 8);
        v = __builtin_bswap64(v);
        auto it = keys.find(v);
        if (it != keys.end()) ++found[it->second];
      }
    }
    std::string list;
    for (auto& [k, n] : found) list += " " + k;
    REXLOG_INFO("find keys: round {} ({} s): {} found:{}", round, (NbaNowMs() - t0) / 1000, found.size(), list);
    if (!every) break;
  }
}

// ---- research: NBAJAM_FIND_BYTES="ms|hex bytes": every place in guest memory holding them.
void FindBytes(const std::string& spec) {   // "ms|hex,hex,..." (several patterns)
  const size_t bar = spec.find('|');
  if (bar == std::string::npos) return;
  const uint64_t ms = std::strtoull(spec.c_str(), nullptr, 10);
  std::vector<std::vector<uint8_t>> pats;
  std::stringstream ss(spec.substr(bar + 1));
  std::string hex;
  while (std::getline(ss, hex, ',')) {
    std::vector<uint8_t> pat;
    for (size_t i = 0; i + 1 < hex.size(); i += 2) pat.push_back(uint8_t(std::strtoul(hex.substr(i, 2).c_str(), nullptr, 16)));
    if (!pat.empty()) pats.push_back(pat);
  }
  const uint64_t t0 = NbaNowMs();
  while (NbaNowMs() - t0 < ms) std::this_thread::sleep_for(std::chrono::milliseconds(100));
  uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
  for (size_t k = 0; k < pats.size(); ++k) {
    const auto& pat = pats[k];
    int n = 0;
    for (const Region& r : Committed()) {
      if (r.lo >= 0xC0000000u) continue;   // (mirrors)
      for (uint64_t a = r.lo; a + pat.size() <= r.hi; a += 4)
        if (base[a] == pat[0] && std::memcmp(base + a, pat.data(), pat.size()) == 0 && ++n <= 40) {
          std::string w;
          for (int o = -32; o < 64; o += 4) { char b[16]; std::snprintf(b, sizeof(b), o == 0 ? " [%08X" : " %08X", Load32(uint32_t(a) + o)); w += b; }
          REXLOG_INFO("find bytes: pattern {} at 0x{:08X}:{}", k, uint32_t(a), w);
        }
    }
    REXLOG_INFO("find bytes: pattern {}: {} found", k, n);
  }
}

void Start() {
  bool was = false;
  if (g_started.compare_exchange_strong(was, true)) {
    std::thread(Worker).detach();
    if (const std::string c = NbaEnv("NBAJAM_CURVE_FIND"); !c.empty())
      std::thread([c] {
        std::this_thread::sleep_for(std::chrono::milliseconds(std::atoll(c.c_str())));
        for (uint32_t p : FindCurves()) {
          std::string w;
          for (uint32_t o = 0; o < 64; o += 4) { char b[16]; std::snprintf(b, sizeof(b), " %08X", Load32(p + o)); w += b; }
          REXLOG_INFO("curve find: 0x{:08X}:{}", p, w);
        }
        REXLOG_INFO("curve find: done");
      }).detach();
    // NBAJAM_RULE_TEST="ms|Name=value,..." (tests): set rules mid-match ('.' in the value: float)
    if (const std::string c = NbaEnv("NBAJAM_RULE_TEST"); !c.empty())
      std::thread([c] {
        std::this_thread::sleep_for(std::chrono::milliseconds(std::atoll(c.c_str())));
        std::string rest = c.substr(c.find('|') + 1);
        std::stringstream ss(rest);
        std::string kv;
        while (std::getline(ss, kv, ',')) {
          const size_t eq = kv.find('=');
          if (eq == std::string::npos) continue;
          const std::string name = kv.substr(0, eq), val = kv.substr(eq + 1);
          const uint32_t e = NbaStatRuleEntry(name.c_str());
          if (!e) { REXLOG_INFO("rule test: {} not found", name); continue; }
          const uint32_t at = Load32(e + 32), before = Load32(at);
          if (val.find('.') != std::string::npos) StoreF(at, float(std::atof(val.c_str())));
          else Store32(at, uint32_t(std::atoi(val.c_str())));
          REXLOG_INFO("rule test: {} 0x{:08X} -> {}", name, before, val);
        }
      }).detach();
    // NBAJAM_POKE_TEST="ms|hexaddr=value,..." (tests): write floats ('.') or words, held for 60 s
    if (const std::string c = NbaEnv("NBAJAM_POKE_TEST"); !c.empty())
      std::thread([c] {
        std::this_thread::sleep_for(std::chrono::milliseconds(std::atoll(c.c_str())));
        std::vector<std::pair<uint32_t, uint32_t>> w;
        std::stringstream ss(c.substr(c.find('|') + 1));
        std::string kv;
        while (std::getline(ss, kv, ',')) {
          const size_t eq = kv.find('=');
          if (eq == std::string::npos) continue;
          const uint32_t a = uint32_t(std::strtoul(kv.substr(0, eq).c_str(), nullptr, 16));
          const std::string v = kv.substr(eq + 1);
          uint32_t bits;
          if (v.find('.') != std::string::npos) { const float f = float(std::atof(v.c_str())); std::memcpy(&bits, &f, 4); }
          else bits = uint32_t(std::strtoul(v.c_str(), nullptr, 0));
          REXLOG_INFO("poke test: 0x{:08X} 0x{:08X} -> 0x{:08X}", a, Load32(a), bits);
          w.push_back({a, bits});
        }
        const uint64_t t0 = NbaNowMs();
        while (NbaNowMs() - t0 < 60000) {
          for (auto [a, bits] : w) Store32(a, bits);
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
      }).detach();
    // NBAJAM_BALL_TEST="ms|k" (tests): the ball's mesh scaled by k
    if (const std::string c = NbaEnv("NBAJAM_BALL_TEST"); !c.empty())
      std::thread([c] {
        std::this_thread::sleep_for(std::chrono::milliseconds(std::atoll(c.c_str())));
        const float k = float(std::atof(c.c_str() + c.find('|') + 1));
        std::lock_guard<std::mutex> g(g_ball_lock);
        const int n = BallFind();
        BallScale(k);
        for (const auto& [a, o] : g_ball_meshes) REXLOG_INFO("ball test: mesh at 0x{:08X}", a);
        REXLOG_INFO("ball test: {} mesh copies scaled x{}", n, k);
      }).detach();
    const std::string keys = NbaEnv("NBAJAM_KEYS_FIND");
    if (!keys.empty()) std::thread(FindKeys, keys).detach();
    const std::string find = NbaEnv("NBAJAM_FIND_BYTES");
    if (!find.empty()) std::thread(FindBytes, find).detach();
  }
}

}  // namespace

void NbaTurboSetUnlimited(int id, bool on) {
  if (id >= 0 && id < kSlots) g_unlimited[id] = on;
}

bool NbaTurboUnlimited(int id) { return id >= 0 && id < kSlots && g_unlimited[id]; }

void NbaTurboPublished(int id, int value) {
  if (id < 0 || id >= kSlots || !g_unlimited[id] || value >= 100) return;
  std::lock_guard<std::mutex> g(g_turbo_lock);
  const float full = TurboMax();
  if (g_rec[id]) {   // known: refill it now as well
    if (IsRecord(g_rec[id])) { StoreF(g_rec[id], full); return; }
    g_rec[id] = 0;
  }
  // narrow down: records now holding max * value / 100 (the published value is rounded)
  const float want = full * float(value) / 100.0f, slack = full / 100.0f + 0.5f;
  auto holds = [&](uint32_t a) {
    const float f = LoadF(a);
    return f >= want - slack && f <= want + slack && IsRecord(a);
  };
  std::vector<uint32_t>& c = g_cands[id];
  std::vector<uint32_t> keep;
  for (uint32_t a : (c.empty() ? g_records : c))
    if (holds(a)) {
      bool taken = false;
      for (int o = 0; o < kSlots; ++o) taken = taken || (o != id && g_rec[o] == a);
      if (!taken) keep.push_back(a);
    }
  c.swap(keep);
  if (c.empty()) g_relist = true;   // the records weren't there yet, or moved
  if (c.size() == 1) {
    g_rec[id] = c[0];
    c.clear();
    StoreF(g_rec[id], full);
    REXLOG_INFO("turbo: slot {}'s meter is 0x{:08X}; kept full ({})", id, g_rec[id], full);
  }
}

// ---------------------------------------------------------------- rubber banding and rules
namespace {

float g_hoop_ft = 10.0f;   // the rim height setting (game.hoop_height_ft), used from the next start

std::atomic<int> g_band{1};   // 0 off, 1 the game's, 2 stronger (x2.5)
constexpr float kBandFactor[3] = {0.0f, 1.0f, 2.5f};
std::mutex g_band_lock;
std::map<uint32_t, std::pair<float, float>> g_curves;   // this match's curves: their own y range
uint32_t g_curves_entry = 0;
uint64_t g_curves_looked = 0;

void BandTick(uint32_t entry) {
  const int band = g_band.load();
  std::lock_guard<std::mutex> g(g_band_lock);
  if (entry != g_curves_entry) { g_curves.clear(); g_curves_entry = entry; g_curves_looked = 0; }
  if (g_curves.empty()) {
    if (band == 1 || NbaNowMs() - g_curves_looked < 5000) return;
    g_curves_looked = NbaNowMs();
    for (uint32_t c : FindCurves()) g_curves[c] = {LoadF(c + 36), LoadF(c + 44)};
    REXLOG_INFO("rubber banding: {} curve(s) this match", g_curves.size());
  }
  const float k = kBandFactor[std::clamp(band, 0, 2)];
  for (const auto& [c, y] : g_curves) {
    if (Load32(c + 20) != 0xC1200000u) continue;   // gone
    if (LoadF(c + 36) != y.first * k) StoreF(c + 36, y.first * k);
    if (LoadF(c + 44) != y.second * k) StoreF(c + 44, y.second * k);
  }
}

struct RuleDef {
  const char* name;
  const char* label;
  bool is_float;
  int lo, hi;
};
const RuleDef kRules[] = {
    {"ShotClock_TimeLimit", "Shot clock (s, 0 = off)", true, 0, 60},
    {"GameClock_TimeLimit", "Quarter length (min)", true, 1, 12},
    {"GameClock_PeriodLimit", "Quarters", false, 1, 8},
    {"ScoringMechanic_2PtJumperPoints", "Points: 2-pt jumper", false, 0, 20},
    {"ScoringMechanic_3PtJumperPoints", "Points: 3-pt jumper", false, 0, 20},
    {"ScoringMechanic_LayupPoints", "Points: layup", false, 0, 20},
    {"ScoringMechanic_ShortDunkPoints", "Points: short dunk", false, 0, 20},
    {"ScoringMechanic_LongDunkPoints", "Points: long dunk", false, 0, 20},
    {"ScoringMechanic_OverDunkPoints", "Points: dunk over someone", false, 0, 20},
    {"ScoringMechanic_ShortAlleyPoints", "Points: short alley-oop", false, 0, 20},
    {"ScoringMechanic_LongAlleyPoints", "Points: long alley-oop", false, 0, 20},
    {"ScoringMechanic_OverAlleyPoints", "Points: alley-oop over someone", false, 0, 20},
    {"ScoringMechanic_TauntShotExtraPoints", "Extra points: taunt shots", false, 0, 20},
    {"ScoringMechanic_Goaltending", "Goaltending called (1/0)", false, 0, 1},
    {"ScoringMechanic_MakeItTakeIt", "Make it, take it (1/0)", false, 0, 1},
    {"OnFire_BasketsToGoOnFire", "Baskets in a row to catch fire", false, 1, 10},
    {"OnFire_OnFireMaxiumBaskets", "Baskets you stay on fire for", false, 1, 30},
    {"OnFire_AlleyOopsToGoOnFire", "Alley-oops to put the team on fire", false, 1, 10},
    {"OnFire_TeamFireDuration", "Team fire duration", false, 1, 100},
    {"HotSpot_BasketsToHotSpotUnlock", "Baskets to unlock hot spots", false, 0, 20},
    {"SuperSpot_Disable", "No super spots (1/0)", false, 0, 1},
    {"PlayerLogic_MiniMan", "Mini players (1/0)", false, 0, 1},
};

std::mutex g_rule_lock;
std::map<std::string, float> g_rule_over;   // the user's values (kept between matches)
std::map<std::string, float> g_rule_game;   // the match's own, before ours went in
uint32_t g_rule_entry = 0;                  // the match they belong to

float RuleRead(const RuleDef& r, bool* ok) {
  const uint32_t e = NbaStatRuleEntry(r.name);
  *ok = e != 0;
  if (!e) return 0;
  const uint32_t at = Load32(e + 32);
  return r.is_float ? LoadF(at) : float(int32_t(Load32(at)));
}
void RuleWrite(const RuleDef& r, float v) {
  const uint32_t e = NbaStatRuleEntry(r.name);
  if (!e) return;
  const uint32_t at = Load32(e + 32);
  if (r.is_float) {
    if (LoadF(at) != v) StoreF(at, v);
  } else if (int32_t(Load32(at)) != int32_t(std::lround(v))) {
    Store32(at, uint32_t(int32_t(std::lround(v))));
  }
}

void RulesTick(uint32_t entry) {
  std::lock_guard<std::mutex> g(g_rule_lock);
  if (entry != g_rule_entry) { g_rule_game.clear(); g_rule_entry = entry; }
  for (const RuleDef& r : kRules) {
    auto it = g_rule_over.find(r.name);
    if (it == g_rule_over.end()) continue;
    if (!g_rule_game.count(r.name)) {
      bool ok = false;
      const float was = RuleRead(r, &ok);
      if (!ok) continue;
      g_rule_game[r.name] = was;
    }
    RuleWrite(r, it->second);
  }
}

}  // namespace

void NbaGameTick() {   // from the worker, ~30 times a second
  const uint32_t entry = NbaStatEntry("PLAYER_TURBO_METER");   // changes with each match
  if (!entry) return;
  static uint64_t slow = 0;
  if (NbaNowMs() - slow < 250) return;
  slow = NbaNowMs();
  static uint32_t last_entry = 0;
  BallTick(entry != last_entry);
  last_entry = entry;
  BandTick(entry);
  RulesTick(entry);
}

void NbaGameSettings(bool save) {
  Start();
  int bits = 0;
  for (int id = 0; id < kSlots; ++id) bits |= g_unlimited[id] ? 1 << id : 0;
  NbaSettingI(save, "game.turbo_unlimited", bits);
  int band = g_band.load();
  NbaSettingI(save, "game.rubber_banding", band);
  NbaSettingF(save, "game.hoop_height_ft", g_hoop_ft);
  if (!save) g_hoop_ft = std::clamp(g_hoop_ft, 6.0f, 16.0f);
  float ball = g_ball_size.load();
  NbaSettingF(save, "game.ball_size", ball);
  if (!save) g_ball_size = std::clamp(ball, 0.25f, 6.0f);
  std::lock_guard<std::mutex> g(g_rule_lock);
  if (save) {
    NbaSettingsErase("game.rule.");
    for (auto& [k, v] : g_rule_over) {
      float x = v;
      NbaSettingF(true, "game.rule." + k, x);
    }
  } else {
    for (int id = 0; id < kSlots; ++id) g_unlimited[id] = (bits >> id) & 1;
    g_band = std::clamp(band, 0, 2);
    for (const RuleDef& r : kRules) {
      float x = -12345.0f;
      NbaSettingF(false, std::string("game.rule.") + r.name, x);
      if (x != -12345.0f) g_rule_over[r.name] = x;
    }
  }
}

void NbaGameUi() {
  Start();
  const bool in_match = NbaStatEntry("PLAYER_TURBO_METER") != 0;
  bool save = false;
  ImGui::SeparatorText("TURBO");
  for (int id = 0; id < kSlots; ++id) {
    std::string who = NbaPlayerSwapNameOf(id);
    if (who.empty()) who = std::string(id < 2 ? "Left" : "Right") + " player " + std::to_string(id % 2 + 1);
    bool on = g_unlimited[id];
    if (ImGui::Checkbox((who + " - unlimited##turbo" + std::to_string(id)).c_str(), &on)) {
      g_unlimited[id] = on;
      save = true;
    }
  }
  if (ImGui::SmallButton("Everyone")) { for (auto& u : g_unlimited) u = true; save = true; }
  ImGui::SameLine();
  if (ImGui::SmallButton("Left side")) {
    g_unlimited[0] = g_unlimited[1] = true;
    g_unlimited[2] = g_unlimited[3] = false;
    save = true;
  }
  ImGui::SameLine();
  if (ImGui::SmallButton("No one")) { for (auto& u : g_unlimited) u = false; save = true; }
  ImGui::TextDisabled("Kept topped up from the first time they use turbo.");

  ImGui::SeparatorText("BALL");
  {
    float k = g_ball_size.load();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12);
    if (ImGui::SliderFloat("Ball size##ball", &k, 0.25f, 6.0f, "x%.2f")) { g_ball_size = k; save = true; }
    ImGui::SameLine();
    if (ImGui::SmallButton("Normal##ball")) { g_ball_size = 1.0f; save = true; }
    ImGui::TextDisabled("How it looks only: it still bounces, and fits the hoop, like a normal ball.");
  }

  ImGui::SeparatorText("HOOPS");
  {
    static const float started_with = g_hoop_ft;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12);
    if (ImGui::SliderFloat("Rim height##hoop", &g_hoop_ft, 6.0f, 16.0f, "%.1f ft")) save = true;
    ImGui::SameLine();
    if (ImGui::SmallButton("10 ft##hoop")) { g_hoop_ft = 10.0f; save = true; }
    if (g_hoop_ft != started_with) ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f), "Restart the game to use it.");
    else ImGui::TextDisabled("Set when the game starts: shots and dunks go to the new height.");
  }

  ImGui::SeparatorText("COMEBACK HELP");
  {
    int band = g_band.load();
    const char* names[3] = {"Off", "The game's (stock)", "Stronger"};
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12);
    if (ImGui::Combo("Trailing side's shooting##band", &band, names, 3)) {
      g_band = band;
      save = true;
    }
    ImGui::TextDisabled("Stock: the trailing side's shots go in up to 10%% more often (the leader's");
    ImGui::TextDisabled("10%% less) at a 10-point gap. Off = no help either way; Stronger = 25%%.");
  }

  ImGui::SeparatorText("RULES");
  if (!in_match) ImGui::TextDisabled("Values show in a match; your changes are kept for later matches.");
  {
    std::lock_guard<std::mutex> g(g_rule_lock);
    for (const RuleDef& r : kRules) {
      ImGui::PushID(r.name);
      bool ok = false;
      const float now = in_match ? RuleRead(r, &ok) : 0.0f;
      auto it = g_rule_over.find(r.name);
      const bool ours = it != g_rule_over.end();
      float v = ours ? it->second : now;
      bool changed = false;
      ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9);
      if (r.is_float) {
        changed = ImGui::SliderFloat(r.label, &v, float(r.lo), float(r.hi), "%.0f");
      } else {
        int i = int(std::lround(v));
        changed = ImGui::SliderInt(r.label, &i, r.lo, r.hi);
        v = float(i);
      }
      if (in_match && !ok && !ours) { ImGui::SameLine(); ImGui::TextDisabled("(not in this mode)"); }
      if (changed && (ok || ours || !in_match)) { g_rule_over[r.name] = v; save = true; }
      if (ours) {
        ImGui::SameLine();
        if (ImGui::SmallButton("Game's")) {
          auto gi = g_rule_game.find(r.name);
          if (gi != g_rule_game.end()) RuleWrite(r, gi->second);
          g_rule_over.erase(r.name);
          g_rule_game.erase(r.name);
          save = true;
        }
      }
      ImGui::PopID();
    }
  }
  ImGui::TextDisabled("Points and the shot clock change at once; quarters and the clock may wait");
  ImGui::TextDisabled("for the next quarter.");
  if (save) NbaGameSettings(true);
}

// ---------------------------------------------------------------- hoop height (from the next start)
// The hoops' stand (stanchion_rig) is set up once, as the game starts: sub_82307BF0 stores each
// joint's default (NbaRigDefault sees each call), and every hoop copies them when it's made.
// The arm's offset (StaticRig.Arm.t, y = 11.94; arm + backboard = 13.35 units = the 10 ft rim)
// lifts everything above it - backboard, rim, net - and the game aims shots and dunks at the rim
// it builds from them, so raising it there raises the hoop for play as well as looks (tested:
// shots and dunks went to a 12 ft rim). The store isn't done when the hook sees the call, so the
// raise goes in at the next call. 1 ft = 1.335 units.
namespace {

float HoopSettingFromFile() {   // the ini, read directly: the panel's settings load later
  const std::filesystem::path path = NbaExeDir() / "live_tweaks.ini";
  FILE* f = _wfopen(path.wstring().c_str(), L"r");
  if (!f) return 10.0f;
  char line[256];
  float ft = 10.0f;
  int lines = 0;
  while (std::fgets(line, sizeof(line), f)) {
    ++lines;
    if (std::strncmp(line, "game.hoop_height_ft=", 20) == 0) ft = float(std::atof(line + 20));
  }
  std::fclose(f);
  (void)lines;
  return std::clamp(ft, 6.0f, 16.0f);
}
}  // namespace

void NbaHoopRigStore(uint32_t self, uint32_t index, const char* name) {
  static const float raise = [] {
    const float ft = HoopSettingFromFile();
    if (ft != 10.0f) REXLOG_INFO("hoop height: rim at {:.1f} ft this run", ft);
    return (ft - 10.0f) * 1.335f;
  }();
  static uint32_t pending_self = 0, pending_index = 0;
  if (pending_self && (self != pending_self || index != pending_index)) {
    const uint32_t values = Load32(pending_self + 64);
    const uint32_t y = values + 16 * pending_index + 4;
    const float was = LoadF(y);
    if (was > 5.0f && was < 30.0f) {
      StoreF(y, was + raise);
      REXLOG_INFO("hoop height: arm {:.2f} -> {:.2f} ({:.1f} ft rim)", was, was + raise, 10.0f + raise / 1.335f);
    }
    pending_self = 0;
  }
  if (raise != 0.0f && std::strcmp(name, "StaticRig.Arm.t") == 0) {
    pending_self = self;
    pending_index = index;
  }
}

float NbaHoopHeightFt() { return g_hoop_ft; }

// The FUN page's animation: the ball at size k this frame (0 = back to the GAME page's size).
void NbaBallAnimate(float k) {
  g_ball_anim = k > 0.0f ? std::clamp(k, 0.25f, 6.0f) : 0.0f;
  std::unique_lock<std::mutex> g(g_ball_lock, std::try_to_lock);   // (never wait on the render thread)
  if (!g.owns_lock() || g_ball_meshes.empty()) return;              // the worker finds it, then keeps up
  const float want = k > 0.0f ? g_ball_anim.load() : g_ball_size.load();
  if (want != g_ball_applied) {
    BallScale(want);
    g_ball_applied = want;
  }
}
