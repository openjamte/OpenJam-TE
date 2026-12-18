// The game's draws as the GPU backend receives them (tools/sdk-patches/0017), and our own
// players (src/live_render.cpp) put in place of the game's.
//
// NBAJAM_DRAW_LOG=1     every 10 s, one 40 ms window of draws, grouped by
//                       vertex shader, pixel shader, index count and primitive.
// NBAJAM_DRAW_FOLLOW=n  in that window, the 24 draws from the first with n indices, in order
//                       (n:count for another number of draws).
// NBAJAM_DRAW_DROP=a,b  drop every draw with one of these index counts.
#include "draw_hook.h"

#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <tuple>

#include <rex/graphics/draw_observer.h>
#include <rex/logging.h>

#include "host.h"
#include "live_render.h"

namespace {

using Clock = std::chrono::steady_clock;

bool g_log = false;
std::set<uint32_t> g_drop;

struct Group {
  uint32_t draws = 0, first = 0, index_base = 0, edram_mode = 0;
};
using Key = std::tuple<uint64_t, uint64_t, uint32_t, uint32_t>;
std::map<Key, Group> g_window;
uint32_t g_window_draws = 0;
Clock::time_point g_window_start, g_next_window;
bool g_in_window = false;
uint32_t g_follow = 0;
int g_follow_left = -1;
int g_follow_count = 24;

void Flush() {
  REXLOG_INFO("draw log: {} draws in the window, {} kinds", g_window_draws, g_window.size());
  std::multimap<uint32_t, std::pair<Key, Group>> by_order;
  for (auto& [k, g] : g_window) by_order.emplace(g.first, std::make_pair(k, g));
  for (auto& [first, kg] : by_order) {
    auto& [k, g] = kg;
    REXLOG_INFO("draw log: #{:4} vs {:016X} ps {:016X} indices {:6} prim {:2} x{:3} edram {} at {:08X}", first,
                std::get<0>(k), std::get<1>(k), std::get<2>(k), std::get<3>(k), g.draws, g.edram_mode,
                g.index_base);
  }
  g_window.clear();
  g_window_draws = 0;
}

// The game's players, by vertex shader (the same for every body build, jersey and pair of
// shoes): per player, jersey, body and shoes, the four players one after another. (The heads
// are other draws, and stay the game's.)
constexpr uint64_t kPlayerShaders[] = {
    0x277BACA6F063FB8Cull,   // jersey
    0x6FF5AADC711E3045ull,   // body
    0xAE41D5B3B45E28A2ull,   // shoes
};
bool g_last_was_player = false;

using Action = rex::graphics::GuestDrawAction;

Action Players(const rex::graphics::GuestDrawInfo& d) {
  bool player = false;
  for (uint64_t vs : kPlayerShaders) player |= d.vertex_shader_hash == vs;
  const bool first = player && !g_last_was_player;
  g_last_was_player = player;
  if (!player) return Action::kKeep;
  // Ours go in at the first of the players' draws, all of them at once (the depth buffer sorts
  // them), with that draw's targets and depth test
  switch (NbaLiveRenderPassMode()) {
    case 1: return first ? Action::kReplace : Action::kDrop;
    case 2: return first ? Action::kAdd : Action::kKeep;
    default: return Action::kKeep;
  }
}

Action Observe(const rex::graphics::GuestDrawInfo& d) {
  if (g_log) {
    auto now = Clock::now();
    if (!g_in_window && now >= g_next_window) {
      g_in_window = true;
      g_window_start = now;
    }
    if (g_in_window) {
      // In order: the draws after the first with the NBAJAM_DRAW_FOLLOW count.
      if (g_follow && d.index_count == g_follow && g_follow_left < 0) g_follow_left = g_follow_count;
      if (g_follow_left > 0) {
        --g_follow_left;
        REXLOG_INFO("draw seq: vs {:016X} ps {:016X} indices {:6} prim {:2} at {:08X} vf0 {:08X}", d.vertex_shader_hash,
                    d.pixel_shader_hash, d.index_count, d.primitive_type, d.index_base,
                    d.registers[0x4800] & ~3u);
      }
      Key k{d.vertex_shader_hash, d.pixel_shader_hash, d.index_count, d.primitive_type};
      auto [it, fresh] = g_window.try_emplace(k);
      if (fresh) {
        it->second.first = g_window_draws;
        it->second.index_base = d.index_base;
        it->second.edram_mode = d.edram_mode;
      }
      ++it->second.draws;
      ++g_window_draws;
      if (now - g_window_start > std::chrono::milliseconds(40)) {
        Flush();
        g_in_window = false;
        g_follow_left = -1;
        g_next_window = now + std::chrono::seconds(10);
      }
    }
  }
  if (!g_drop.empty() && g_drop.count(d.index_count)) return Action::kDrop;
  return Players(d);
}

}  // namespace

void NbaDrawHookStart() {
  g_log = NbaEnvOn("NBAJAM_DRAW_LOG");
  if (auto f = NbaEnv("NBAJAM_DRAW_FOLLOW"); !f.empty()) {
    g_follow = uint32_t(std::stoul(f));
    if (auto colon = f.find(':'); colon != std::string::npos) g_follow_count = std::stoi(f.substr(colon + 1));
  }
  std::stringstream drop(NbaEnv("NBAJAM_DRAW_DROP"));
  for (std::string n; std::getline(drop, n, ',');) {
    if (!n.empty()) g_drop.insert(uint32_t(std::stoul(n)));
  }
  g_next_window = Clock::now() + std::chrono::seconds(10);
  rex::graphics::SetGuestDrawObserver(&Observe);
  REXLOG_INFO("draw hook: log {}, dropping {} index counts", g_log, g_drop.size());
}
