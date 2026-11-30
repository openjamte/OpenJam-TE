// NBA JAM: On Fire Edition - a player's jersey number and back name, changed during a match.
//
// How the game does it (nbajam-ofe-tools docs/RUNTIME_FINDINGS.md): while a match loads, it
// fills a 56-byte record per player on court (+0 match slot, +4 roster row, +12 team, +16
// jersey number, +20 home / away, +40 the name on the back, upper case, 16 bytes), and
// sub_82263E58(context, slot, player) draws the jersey from it: the team's jersey font
// ("jersey_font_<team>_<home/away>"), the back name into the slot's name target and the
// number into its number target, which the jersey shader then samples. Drawing it again after
// changing the record is all a new number takes.
//
// NbaJerseySeen is a hook just after that function has looked the record up (0x82263E7C), so
// each slot's (context, player, record) is known from the match's own set-up; NbaJerseySet
// asks for a change; NbaJerseyPump (the pad hook, on the game thread) writes the record and
// calls the function again.

#include "jersey.h"

#include <cctype>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <chrono>
#include <cstdlib>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

#include "guest_base.h"
#include "host.h"

namespace {

constexpr uint32_t kDrawJersey = 0x82263E58;
constexpr int kSlots = 8;

struct Seen {
  uint32_t context = 0, player = 0, record = 0;
};
Seen g_seen[kSlots];

struct Ask {
  int slot;
  int number;
  std::string name;
};
std::mutex g_lock;
std::vector<Ask> g_asks;

uint8_t* Base() { return reinterpret_cast<uint8_t*>(NbaGuestBase()); }

void Store32(uint32_t a, uint32_t v) {
  uint8_t* p = Base() + a;
  p[0] = uint8_t(v >> 24);
  p[1] = uint8_t(v >> 16);
  p[2] = uint8_t(v >> 8);
  p[3] = uint8_t(v);
}

}  // namespace

void NbaJerseySeen(PPCRegister& r3, PPCRegister& r29, PPCRegister& r30, PPCRegister& r31) {
  // NBAJAM_JERSEY_TEST="ms:slot:number:name,..." (tests): those changes at those times
  static bool test_started = [] {
    const std::string plan = NbaEnv("NBAJAM_JERSEY_TEST");
    if (!plan.empty())
      std::thread([plan] {
        const uint64_t t0 = NbaNowMs();
        std::stringstream ss(plan);
        std::string step;
        while (std::getline(ss, step, ',')) {
          std::stringstream fs(step);
          std::string ms, slot, number, name;
          std::getline(fs, ms, ':');
          std::getline(fs, slot, ':');
          std::getline(fs, number, ':');
          std::getline(fs, name, ':');
          while (NbaNowMs() - t0 < std::strtoull(ms.c_str(), nullptr, 10))
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
          NbaJerseySet(std::atoi(slot.c_str()), std::atoi(number.c_str()), name);
        }
      }).detach();
    return true;
  }();
  (void)test_started;
  const int slot = int(r30.u32);
  if (slot < 0 || slot >= kSlots || !r3.u32) return;
  std::lock_guard<std::mutex> g(g_lock);
  g_seen[slot] = {r29.u32, r31.u32, r3.u32};
}

bool NbaJerseyKnown(int slot) {
  std::lock_guard<std::mutex> g(g_lock);
  return slot >= 0 && slot < kSlots && g_seen[slot].record;
}

void NbaJerseySet(int slot, int number, const std::string& name) {
  std::lock_guard<std::mutex> g(g_lock);
  g_asks.push_back({slot, number, name});
}

void NbaJerseyPump(PPCRegister& r3) {
  std::vector<Ask> asks;
  Seen seen[kSlots];
  {
    std::lock_guard<std::mutex> g(g_lock);
    if (g_asks.empty()) return;
    asks.swap(g_asks);
    std::memcpy(seen, g_seen, sizeof(seen));
  }
  constexpr uint64_t kImageBase = 0x82000000ull, kImageSize = 0xC50000ull, kCodeBase = 0x82200000ull;
  uint8_t* base = Base();
  PPCFunc* f = *reinterpret_cast<PPCFunc**>(base + kImageBase + kImageSize + (uint64_t(kDrawJersey) - kCodeBase) * 2);
  if (!f) return;
  PPCContext& ctx = *reinterpret_cast<PPCContext*>(&r3);
  const PPCContext saved = ctx;   // the hook's caller carries on as if nothing happened
  for (const Ask& a : asks) {
    if (a.slot < 0 || a.slot >= kSlots || !seen[a.slot].record) continue;
    const Seen& s = seen[a.slot];
    // the record still this slot's (a new match reuses the memory)
    if (Base()[s.record + 3] != uint8_t(a.slot)) continue;
    if (a.number >= 0 && a.number <= 99) Store32(s.record + 16, uint32_t(a.number));
    if (!a.name.empty()) {
      char name[16] = {};
      for (size_t i = 0; i < a.name.size() && i < 15; ++i)
        name[i] = char(std::toupper(static_cast<unsigned char>(a.name[i])));
      std::memcpy(Base() + s.record + 40, name, 16);
    }
    ctx.r3.u64 = s.context;
    ctx.r4.u64 = uint64_t(a.slot);
    ctx.r5.u64 = s.player;
    f(ctx, base);
    REXLOG_INFO("jersey: slot {} now #{} {}", a.slot, a.number, a.name);
  }
  ctx = saved;
}
