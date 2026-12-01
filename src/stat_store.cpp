// NBA JAM: On Fire Edition - the match's keyed store of per-player values (ratings and more).
//
// sub_82712CB0(entry, id, value, listeners) stores value at entry[+32][id - entry[+8]] and
// tells the listeners. The match's loader (sub_822C8570) fills it at tip-off with each
// player's ratings under names like PLAYER_RATING_SPEED (FNV-1 hashed, sub_8238DDF8).
// The ten rating entries are remembered as the match fills them, so a player's ratings can be
// read and rewritten during play (src/player_swap.cpp): gameplay reads them from the arrays
// all the time (sub_8270E6F8), as rating / 10, indexed by the player's slot in the match.
// NBAJAM_STAT_LOG=1 logs what is stored (research).

#include "stat_store.h"
#include "game_tweaks.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "guest_base.h"
#include "host.h"

namespace {

uint32_t Load32(uint32_t a) {
  uint32_t v;
  std::memcpy(&v, reinterpret_cast<uint8_t*>(NbaGuestBase()) + a, 4);
  return __builtin_bswap32(v);
}

uint32_t Fnv1(const char* s) {
  uint32_t h = 0x811C9DC5u;
  for (; *s; ++s) h = (h * 0x01000193u) ^ uint8_t(*s);
  return h;
}

const char* const kNames[] = {"PLAYER_RATING_SPEED", "PLAYER_RATING_3PT_SHOOTING", "PLAYER_RATING_2PT_SHOOTING",
                              "PLAYER_RATING_DUNK", "PLAYER_RATING_PASS", "PLAYER_RATING_DRIBBLE",
                              "PLAYER_RATING_STEAL", "PLAYER_RATING_BLOCK", "PLAYER_RATING_STRENGTH",
                              "PLAYER_RATING_CLUTCH", "PLAYER_SCALED_HEIGHT"};
constexpr int kKeys = 11;   // the ten ratings, then the height scale (the table the game copies into
                            // each player's skeleton every frame; src/body_scale.cpp scales it too)

// More of the store's per-player keys, for the log (research).
const char* const kOther[] = {"PLAYER_PACKAGE_DUNK", "PLAYER_PACKAGE_SHOT", "PLAYER_PACKAGE_LOCO",
                              "PLAYER_TENDENCY_ANKLEBREAKER", "PLAYER_TENDENCY_FADEAWAY",
                              "PLAYER_TENDENCY_PERIMETER", "PLAYER_TENDENCY_STEAL", "PLAYER_SPEECH_ID",
                              "PLAYER_WEIGHT", "PLAYER_HANDEDNESS", "PLAYER_ARCHETYPE", "PLAYER_HEIGHT",
                              "PLAYER_DB_ID", "PLAYER_INDEX", "PLAYER_HOTSPOT_ID", "PLAYER_FIRST_NAME",
                              "PLAYER_LAST_NAME", "PLAYER_HEAD", "PLAYER_BODY", "PLAYER_JERSEY", "PLAYER_SHOES",
                              "PLAYER_ASSET_ID", "PLAYER_TEAM_INDEX", "PLAYER_POSITION", "PLAYER_COLOUR"};

std::mutex g_lock;
std::map<uint32_t, int> g_entries;   // entry -> calls logged
std::map<uint32_t, std::string> g_labels;   // entry -> key name (log)
int g_logged = 0;
std::atomic<uint32_t> g_rating[kKeys];   // the entries (0 = not seen)

void Store32(uint32_t a, uint32_t v) {
  v = __builtin_bswap32(v);
  std::memcpy(reinterpret_cast<uint8_t*>(NbaGuestBase()) + a, &v, 4);
}

// Where entry k keeps match slot id's value (0 if unknown).
uint32_t Slot(int k, int id) {
  const uint32_t e = g_rating[k].load();
  if (!e) return 0;
  const uint32_t values = Load32(e + 32);
  const int32_t first = int32_t(Load32(e + 8));
  if (values < 0x40000000u || id < first || id - first > 64) return 0;
  return values + uint32_t(4 * (id - first));
}

}  // namespace

void NbaStatSet(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5, PPCRegister& r1) {
  {
    static uint32_t hashes[kKeys] = {};
    static bool made = false;
    if (!made) { for (int k = 0; k < kKeys; ++k) hashes[k] = Fnv1(kNames[k]); made = true; }
    const uint32_t h = Load32(r3.u32 + 4);
    for (int k = 0; k < kKeys; ++k)
      if (h == hashes[k]) g_rating[k] = r3.u32;
    // unlimited turbo (src/game_tweaks.cpp): the meter's new value, whatever the game worked out,
    // becomes full
    static const uint32_t turbo = Fnv1("PLAYER_TURBO_METER");
    if (h == turbo) NbaTurboFindStep(r4.s32, r5.s32);
    // research: NBAJAM_TURBO_CHAIN=1 logs who sets the meter (the saved return addresses)
    static const bool chain = NbaEnvOn("NBAJAM_TURBO_CHAIN");
    static int chains = 0;
    if (h == turbo && chain && chains < 40 && r5.s32 != 100) {
      ++chains;
      std::string s;
      uint32_t frame = r1.u32;
      for (int d = 0; d < 10 && frame > 0x70000000u && frame < 0x80000000u; ++d) {
        const uint32_t back = Load32(frame);
        if (back <= frame || back >= 0x80000000u) break;
        char b[16];
        std::snprintf(b, sizeof(b), " %08X", Load32(back - 8));
        s += b;
        frame = back;
      }
      REXLOG_INFO("turbo chain: slot {} value {}:{}", r4.s32, r5.s32, s);
    }
    if (h == turbo) NbaTurboPublished(r4.s32, r5.s32);
    if (h == turbo && NbaTurboUnlimited(r4.s32)) {
      static const bool log_turbo = NbaEnvOn("NBAJAM_TURBO_LOG");
      if (log_turbo && r5.u32 != 100u) REXLOG_INFO("turbo: slot {} wanted {}, kept full", r4.s32, r5.s32);
      r5.u64 = 100u;
    }
  }
  static const bool log = NbaEnvOn("NBAJAM_STAT_LOG");
  if (!log) return;
  std::lock_guard<std::mutex> g(g_lock);
  const uint32_t entry = r3.u32;
  auto it = g_entries.find(entry);
  static const int per_entry = NbaEnvOn("NBAJAM_STAT_LOG_ALL") ? 400 : 12;
  if (it != g_entries.end() && it->second >= per_entry) return;   // enough of any one entry
  if (g_logged >= (per_entry > 12 ? 60000 : 3000)) return;
  ++g_logged;
  if (it == g_entries.end()) {
    std::string label;
    const uint32_t h = Load32(entry + 4);
    for (const char* n : kNames)
      if (Fnv1(n) == h) label = n;
    for (const char* n : kOther)
      if (Fnv1(n) == h) label = n;
    g_labels[entry] = label;
    std::string words;
    for (int w = 0; w < 12; ++w) {
      char b[12];
      std::snprintf(b, sizeof(b), " %08X", Load32(entry + uint32_t(4 * w)));
      words += b;
    }
    REXLOG_INFO("stat store: entry 0x{:08X} {}:{}", entry, label.empty() ? "?" : label, words);
    g_entries[entry] = 0;
  }
  g_entries[entry]++;
  float f;
  std::memcpy(&f, &r5.u32, 4);
  REXLOG_INFO("stat store: set {} [0x{:08X}] id {} = {} (0x{:08X}, as float {:.4g})",
              g_labels[entry].empty() ? "?" : g_labels[entry], entry, r4.s32, r5.s32, r5.u32, f);
}

bool NbaStatRatings(int id, float out[10]) {
  for (int k = 0; k < 10; ++k) {
    const uint32_t a = Slot(k, id);
    if (!a) return false;
    const uint32_t v = Load32(a);
    std::memcpy(&out[k], &v, 4);
  }
  return true;
}

bool NbaStatSetRatings(int id, const float in[10]) {
  for (int k = 0; k < 10; ++k)
    if (!Slot(k, id)) return false;
  for (int k = 0; k < 10; ++k) {
    uint32_t v;
    std::memcpy(&v, &in[k], 4);
    Store32(Slot(k, id), v);
  }
  return true;
}

int NbaStatFindPlayer(const float want[10]) {
  int best = -1;
  float best_err = 0.05f;
  for (int id = 0; id < 8; ++id) {
    float have[10];
    if (!NbaStatRatings(id, have)) continue;
    float err = 0;
    for (int k = 0; k < 10; ++k) err += std::fabs(have[k] - want[k]);
    if (err < best_err) { best_err = err; best = id; }
  }
  return best;
}

bool NbaStatHeight(int id, float* out) {
  const uint32_t a = Slot(10, id);
  if (!a) return false;
  const uint32_t v = Load32(a);
  std::memcpy(out, &v, 4);
  return true;
}

bool NbaStatSetHeight(int id, float scale) {
  const uint32_t a = Slot(10, id);
  if (!a || !(scale > 0.3f && scale < 3.0f)) return false;
  uint32_t v;
  std::memcpy(&v, &scale, 4);
  Store32(a, v);
  return true;
}

// ---------------------------------------------------------------- any key, by name
// The store's entries for one match sit together (0x40 apart, near the rating ones); an entry
// starts [flags, FNV-1(name), first id (-1), ...], with its values at +32.
uint32_t NbaStatEntry(const char* key) {
  static std::mutex lock;
  static std::map<std::string, uint32_t> found;
  std::lock_guard<std::mutex> g(lock);
  const uint32_t near = g_rating[0].load();
  if (!near) return 0;
  auto it = found.find(key);
  if (it != found.end() && Load32(it->second + 4) == Fnv1(key)) return it->second;
  const uint32_t h = Fnv1(key);
  for (uint32_t a = near - 0x8000; a < near + 0x8000; a += 4)
    if (Load32(a + 4) == h && Load32(a + 8) == 0xFFFFFFFFu && Load32(a + 32) >= 0x40000000u) {
      found[key] = a;
      REXLOG_INFO("stat store: {} at 0x{:08X} (values 0x{:08X})", key, a, Load32(a + 32));
      return a;
    }
  return 0;
}

namespace {
uint32_t SlotOf(uint32_t e, int id) {
  if (!e) return 0;
  const uint32_t values = Load32(e + 32);
  const int32_t first = int32_t(Load32(e + 8));
  if (values < 0x40000000u || id < first || id - first > 64) return 0;
  return values + uint32_t(4 * (id - first));
}
}  // namespace

// The match's rules (GameClock_TimeLimit, PlayerTurbo_MaxValue, ...) sit in the same store as
// one-value entries: [9, FNV-1(name), 0, ...], the value at *(entry + 32).
uint32_t NbaStatRuleEntry(const char* key) {
  static std::mutex lock;
  static std::map<std::string, uint32_t> found;
  std::lock_guard<std::mutex> g(lock);
  const uint32_t near = g_rating[0].load();
  if (!near) return 0;
  const uint32_t h = Fnv1(key);
  auto it = found.find(key);
  if (it != found.end() && Load32(it->second + 4) == h) return it->second;
  for (uint32_t a = near - 0x8000; a < near + 0x8000; a += 4)
    if (Load32(a + 4) == h && Load32(a + 8) == 0u && Load32(a + 32) >= 0x40000000u) {
      found[key] = a;
      REXLOG_INFO("stat store: rule {} at 0x{:08X} (value at 0x{:08X})", key, a, Load32(a + 32));
      return a;
    }
  return 0;
}

bool NbaStatRuleInt(const char* key, int32_t* out) {
  const uint32_t e = NbaStatRuleEntry(key);
  if (!e) return false;
  *out = int32_t(Load32(Load32(e + 32)));
  return true;
}

bool NbaStatGetInt(const char* key, int id, uint32_t* out) {
  const uint32_t a = SlotOf(NbaStatEntry(key), id);
  if (!a) return false;
  *out = Load32(a);
  return true;
}

bool NbaStatSetInt(const char* key, int id, uint32_t v) {
  const uint32_t a = SlotOf(NbaStatEntry(key), id);
  if (!a) return false;
  Store32(a, v);
  return true;
}

// ---------------------------------------------------------------- text values
// A text value is kept as its FNV-1 hash, with the text in the entry's own table so readers
// (sub_827145A0) can turn the hash back into the text - an unknown hash reads as nothing. So
// text is set through the game's setter, sub_82714620(entry, id, text, listeners = 0), which
// adds it to the table first; that's a guest call, made from the pad hook on a game thread.
namespace {
struct TextAsk { std::string key; int id; std::string text; };
std::mutex g_text_lock;
std::vector<TextAsk> g_text_asks;

uint32_t GuestText(const std::string& s) {
  static std::map<std::string, uint32_t> made;   // (g_text_lock held)
  auto it = made.find(s);
  if (it != made.end()) return it->second;
  auto* kernel = rex::system::kernel_state();
  if (!kernel || !kernel->memory()) return 0;
  const uint32_t at = kernel->memory()->SystemHeapAlloc(uint32_t(s.size() + 1));
  if (!at) return 0;
  std::memcpy(reinterpret_cast<uint8_t*>(NbaGuestBase()) + at, s.c_str(), s.size() + 1);
  made[s] = at;
  return at;
}
}  // namespace

void NbaStatSetText(const char* key, int id, const std::string& text) {
  std::lock_guard<std::mutex> g(g_text_lock);
  g_text_asks.push_back({key, id, text});
}

void NbaStatPump(PPCRegister& r3) {
  std::vector<TextAsk> asks;
  {
    std::lock_guard<std::mutex> g(g_text_lock);
    if (g_text_asks.empty()) return;
    asks.swap(g_text_asks);
  }
  constexpr uint32_t kSetText = 0x82714620;
  constexpr uint64_t kImageBase = 0x82000000ull, kImageSize = 0xC50000ull, kCodeBase = 0x82200000ull;
  uint8_t* base = reinterpret_cast<uint8_t*>(NbaGuestBase());
  PPCFunc* f = *reinterpret_cast<PPCFunc**>(base + kImageBase + kImageSize + (uint64_t(kSetText) - kCodeBase) * 2);
  if (!f) return;
  PPCContext& ctx = *reinterpret_cast<PPCContext*>(&r3);
  const PPCContext saved = ctx;   // the hook's caller carries on as if nothing happened
  for (const TextAsk& a : asks) {
    const uint32_t entry = NbaStatEntry(a.key.c_str());
    uint32_t text;
    {
      std::lock_guard<std::mutex> g(g_text_lock);
      text = GuestText(a.text);
    }
    if (!entry || !text) continue;
    ctx.r3.u64 = entry;
    ctx.r4.u64 = uint64_t(int64_t(a.id));
    ctx.r5.u64 = text;
    ctx.r6.u64 = 0;
    f(ctx, base);
    REXLOG_INFO("stat store: {} for slot {} = {}", a.key, a.id, a.text);
  }
  ctx = saved;
}

bool NbaStatSetTextIfLoaded(const char* key, int id, const std::string& text) {
  // Only a value another player in the match already has: its hash is in the entry's table and
  // whatever it names (a package's animations) is loaded. Others broke rendering for everyone
  // (packages not loaded in this match), so they're left alone.
  const uint32_t h = Fnv1(text.c_str());
  bool known = false;
  for (int other = 0; other < 8 && !known; ++other) {
    uint32_t v;
    if (other != id && NbaStatGetInt(key, other, &v) && v == h) known = true;
  }
  if (!known) return false;
  return NbaStatSetInt(key, id, h);
}
