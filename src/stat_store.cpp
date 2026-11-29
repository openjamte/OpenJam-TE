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

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

#include <rex/logging.h>
#include <rex/ppc/context.h>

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

std::mutex g_lock;
std::map<uint32_t, int> g_entries;   // entry -> calls logged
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

void NbaStatSet(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5) {
  {
    static uint32_t hashes[kKeys] = {};
    static bool made = false;
    if (!made) { for (int k = 0; k < kKeys; ++k) hashes[k] = Fnv1(kNames[k]); made = true; }
    const uint32_t h = Load32(r3.u32 + 4);
    for (int k = 0; k < kKeys; ++k)
      if (h == hashes[k]) g_rating[k] = r3.u32;
  }
  static const bool log = NbaEnvOn("NBAJAM_STAT_LOG");
  if (!log) return;
  std::lock_guard<std::mutex> g(g_lock);
  if (g_logged >= 600) return;
  ++g_logged;
  const uint32_t entry = r3.u32;
  auto it = g_entries.find(entry);
  if (it == g_entries.end()) {
    std::string label;
    for (int w = 0; w < 16; ++w) {
      const uint32_t v = Load32(entry + uint32_t(4 * w));
      for (const char* n : kNames)
        if (Fnv1(n) == v) label += std::string(" ") + n + "@+" + std::to_string(4 * w);
    }
    std::string words;
    for (int w = 0; w < 12; ++w) {
      char b[12];
      std::snprintf(b, sizeof(b), " %08X", Load32(entry + uint32_t(4 * w)));
      words += b;
    }
    REXLOG_INFO("stat store: entry 0x{:08X}{}:{}", entry, label, words);
    g_entries[entry] = 0;
  }
  REXLOG_INFO("stat store: set 0x{:08X} id {} = {} (0x{:08X})", entry, r4.s32, r5.s32, r5.u32);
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
