// NBA JAM: On Fire Edition - tracing the roster database lookups (research).
//
// sub_822A9AC8(r3 = field, r4 = table, r5 = row) is the game's lookup of one database value;
// every read of the database during a match's set-up goes through it. NBAJAM_DB_TRACE="from_ms,to_ms":
// between those times, which (table, field)s are read by whom, with a few (row, value) samples each,
// logged when the window closes. Inert otherwise.

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include <rex/logging.h>
#include <rex/ppc/context.h>

#include "guest_base.h"
#include "host.h"

namespace {

struct Window {
  uint64_t from = 0, to = 0;
  bool on = false;
};

const Window& TheWindow() {
  static const Window w = [] {
    Window x;
    const std::string v = NbaEnv("NBAJAM_DB_TRACE");
    if (v.empty()) return x;
    x.from = std::strtoull(v.c_str(), nullptr, 10);
    const size_t comma = v.find(',');
    x.to = comma == std::string::npos ? x.from + 30000 : std::strtoull(v.c_str() + comma + 1, nullptr, 10);
    x.on = true;
    return x;
  }();
  return w;
}

uint64_t g_t0 = 0;
thread_local uint32_t t_field = 0, t_table = 0, t_row = 0;
std::mutex g_lock;
// (table, field, caller) -> samples of (row, value), and a count
std::map<std::tuple<uint32_t, uint32_t, uint32_t>, std::pair<int, std::vector<std::pair<uint32_t, uint32_t>>>> g_seen;
bool g_done = false;

uint32_t Load32(uint32_t a) {
  const uint8_t* p = reinterpret_cast<const uint8_t*>(NbaGuestBase()) + a;
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

void Report() {
  REXLOG_INFO("db trace: {} (table, field, caller)s", g_seen.size());
  for (const auto& [key, val] : g_seen) {
    std::string s;
    for (const auto& [row, v] : val.second) s += " " + std::to_string(row) + "=" + std::to_string(int32_t(v));
    REXLOG_INFO("db trace: table {} field {} from 0x{:08X} x{}:{}", std::get<0>(key), std::get<1>(key), std::get<2>(key), val.first, s);
  }
}

}  // namespace

void NbaDbGetEnter(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5) {
  if (!TheWindow().on) return;
  t_field = r3.u32;
  t_table = r4.u32;
  t_row = r5.u32;
}

void NbaDbGetExit(PPCRegister& r1, PPCRegister& r3) {
  const Window& w = TheWindow();
  if (!w.on) return;
  if (!g_t0) {
    g_t0 = NbaNowMs();
    std::thread([] {   // the report when the window closes, lookups or not
      while (NbaNowMs() - g_t0 <= TheWindow().to) std::this_thread::sleep_for(std::chrono::milliseconds(200));
      std::lock_guard<std::mutex> g(g_lock);
      if (!g_done) {
        g_done = true;
        Report();
      }
    }).detach();
  }
  const uint64_t t = NbaNowMs() - g_t0;
  std::lock_guard<std::mutex> g(g_lock);
  if (g_done) return;
  if (t > w.to) {
    g_done = true;
    Report();
    return;
  }
  if (t < w.from) return;
  const uint32_t caller = Load32(r1.u32 + 112 - 8);   // the saved link register
  auto& e = g_seen[{t_table, t_field, caller}];
  ++e.first;
  if (e.second.size() < 16) e.second.emplace_back(t_row, r3.u32);
}
