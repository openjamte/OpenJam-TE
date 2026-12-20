// The game's draws as the GPU backend receives them (tools/sdk-patches/0017), and our own
// players (src/live_render.cpp) put in place of the game's.
//
// NBAJAM_DRAW_LOG=1     every 10 s, one 40 ms window of draws, grouped by
//                       vertex shader, pixel shader, index count and primitive.
// NBAJAM_DRAW_FOLLOW=n  in that window, the 24 draws from the first with n indices, in order
//                       (n:count for another number of draws).
// NBAJAM_DRAW_DROP=a,b  drop every draw with one of these index counts.
// NBAJAM_DRAW_DROP_VS=h,h  drop every draw whose vertex shader's hash starts with one of these
//                       (8 hex digits).
#include "draw_hook.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <tuple>

#include <rex/graphics/draw_observer.h>
#include <rex/logging.h>

#include "guest_base.h"
#include "host.h"
#include "live_render.h"

namespace {

using Clock = std::chrono::steady_clock;

bool g_log = false;
std::set<uint32_t> g_drop;
std::set<uint32_t> g_drop_vs;   // vertex shaders' hashes' first 8 hex digits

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

// The heads. The game draws its 3D world in three screen tiles (4x MSAA in EDRAM), each: the
// arena (boards, crowd, hoops), the players, then their heads - pictures, each a quad facing the
// camera, blended, writing depth over the whole square (corners too) - then a full-screen pass
// (no depth test), and the tile's resolve. Our lasers go in just before the heads' quads, in each
// tile (GuestDrawAction::kLateBefore: the pictures cover the beams behind them), our smoke just
// after them (kLastBefore: fogging them too); the quads don't write depth (nothing after them
// tests it but our smoke, which their squares would cut away around each head).
constexpr uint64_t kHeadShaders[] = {0x1C208A353DD8EE66ull};
bool g_last_was_head = false;

// A player's draws: gathered jersey, body, shoes in turn, kept by his body texture
std::mutex g_seen_lock;
std::map<uint32_t, NbaPlayerDraws> g_player_draws;   // by body texture
NbaPlayerDraws g_pending;
int g_pending_next = 0;   // the part expected next

void Gather(const rex::graphics::GuestDrawInfo& d, int part) {
  if (part != g_pending_next) {   // out of turn: start again at a jersey
    g_pending_next = 0;
    if (part != 0) return;
  }
  const uint32_t* r = d.registers;
  NbaPlayerPartDraw& p = g_pending.part[part];
  p.seen = true;
  // vertex constants c0.., pixel constants c256.. in the register file
  std::memcpy(p.vs, r + 0x4000 + 192 * 4, sizeof(p.vs));
  std::memcpy(p.ps, r + 0x4000 + (256 + 192) * 4, sizeof(p.ps));
  std::memcpy(p.ps255, r + 0x4000 + (256 + 255) * 4, sizeof(p.ps255));
  p.ps_bools = r[0x4904];
  std::memcpy(p.fetch, r + 0x4800, sizeof(p.fetch));
  if (part == 1) g_pending.body_texture = r[0x4800 + 1 * 6 + 1] & 0x1FFFF000u;
  g_pending_next = part + 1;
  if (part == 2) {
    g_pending_next = 0;
    std::lock_guard<std::mutex> g(g_seen_lock);
    g_player_draws[g_pending.body_texture] = g_pending;
  }
}

using Action = rex::graphics::GuestDrawAction;

Action Players(const rex::graphics::GuestDrawInfo& d) {
  bool player = false;
  for (int i = 0; i < 3; ++i)
    if (d.vertex_shader_hash == kPlayerShaders[i]) {
      player = true;
      Gather(d, i);
    }
  const bool first = player && !g_last_was_player;
  g_last_was_player = player;
  bool head = false;
  for (uint64_t h : kHeadShaders) head |= d.vertex_shader_hash == h;
  const bool heads_start = head && !g_last_was_head, heads_end = !head && g_last_was_head;
  g_last_was_head = head;
  if (NbaLiveRenderPassMode() != 0) {
    const bool own = NbaLiveRenderPassMode() == 1 && NbaLiveRenderOwnHeads();   // characters with their own
    if (heads_start) return own ? Action::kLateInstead : Action::kLateBeforeNoDepthWrite;
    if (head) return own ? Action::kDrop : Action::kNoDepthWrite;
    if (heads_end) return Action::kLastBefore;
  }
  if (!player) return Action::kKeep;
  // Ours go in at the first of the players' draws, all of them at once (the depth buffer sorts
  // them), with that draw's targets and depth test - posed as the frame it's in, and with its
  // camera
  if (first && NbaLiveRenderPassMode() != 0) NbaLiveRenderAtPlayers(d.registers);
  switch (NbaLiveRenderPassMode()) {
    case 1: return first ? Action::kReplace : Action::kDrop;
    case 2: return first ? Action::kAdd : Action::kKeep;
    default: return Action::kKeep;
  }
}

// The ball in play: its draw's world translation (RUNTIME_FINDINGS.md). The other ball draws -
// the menus' spinning ball (E8D05181), its shadow (D539238D) - aren't it.
constexpr uint64_t kBallShader = 0xBD05FF089B14F20Eull;
std::mutex g_ball_lock;
float g_ball[3] = {};
Clock::time_point g_ball_at{};

void BallSeen(const rex::graphics::GuestDrawInfo& d) {
  if (d.vertex_shader_hash != kBallShader) return;
  const float* t = reinterpret_cast<const float*>(d.registers + 0x4000 + 195 * 4);
  std::lock_guard<std::mutex> g(g_ball_lock);
  std::memcpy(g_ball, t, sizeof(g_ball));
  g_ball_at = Clock::now();
}

Action Observe(const rex::graphics::GuestDrawInfo& d) {
  BallSeen(d);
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
        // and where it draws: RB_SURFACE_INFO, RB_COLOR_INFO, RB_DEPTH_INFO, PA_SC_WINDOW_OFFSET,
        // RB_DEPTHCONTROL, RB_BLENDCONTROL0
        const uint32_t* r = d.registers;
        REXLOG_INFO("draw seq: vs {:016X} ps {:016X} indices {:6} prim {:2} at {:08X} vf0 {:08X} surf {:08X} col {:08X} "
                    "dep {:08X} off {:08X} dc {:08X} bl {:08X}",
                    d.vertex_shader_hash, d.pixel_shader_hash, d.index_count, d.primitive_type, d.index_base,
                    r[0x4800] & ~3u, r[0x2000], r[0x2001], r[0x2002], r[0x2080], r[0x2200], r[0x2201]);
        // NBAJAM_DRAW_TEXTURES=1: and the textures bound (fetch constants of type 2)
        static const bool textures = NbaEnvOn("NBAJAM_DRAW_TEXTURES");
        // and the pixel shader's c192..c200 (pixel constants are c256+ in the register file) and
        // bools b128.. (the jersey's name/number placement)
        if (textures && d.vertex_shader_hash == 0x277BACA6F063FB8Cull) {
          for (int c = 192; c <= 255; c = c == 200 ? 253 : c + 1) {
            const float* v = reinterpret_cast<const float*>(d.registers + 0x4000 + (256 + c) * 4);
            REXLOG_INFO("draw seq:   c{}: {} {} {} {}", c, v[0], v[1], v[2], v[3]);
          }
          REXLOG_INFO("draw seq:   b128..159: {:08X}", d.registers[0x4904]);
        }
        for (int slot = 0; textures && slot < 32; ++slot) {
          const uint32_t* f = d.registers + 0x4800 + slot * 6;
          if ((f[0] & 3) != 2) continue;
          REXLOG_INFO("draw seq:   tex {:2}: {:08X} fmt {:2} {}x{} tiled {} ({:08X} {:08X} {:08X} {:08X})", slot,
                      f[1] & 0xFFFFF000u, f[1] & 0x3F, (f[2] & 0x1FFF) + 1, ((f[2] >> 13) & 0x1FFF) + 1, f[0] >> 31,
                      f[0], f[1], f[2], f[3]);
          // NBAJAM_DRAW_DUMP=folder: each 32-bit texture's bytes as they are in memory (tiled,
          // pitch x height rounded to 32), once per address, for tools to look at
          static const std::string dump = NbaEnv("NBAJAM_DRAW_DUMP");
          static std::set<uint32_t> dumped;
          const uint32_t at = f[1] & 0xFFFFF000u;
          if (!dump.empty() && (f[1] & 0x3F) == 6 && dumped.insert(at).second) {
            const uint32_t pitch = ((f[0] >> 22) & 0x1FF) * 32, h = (((f[2] >> 13) & 0x1FFF) + 32) & ~31u;
            char name[64];
            std::snprintf(name, sizeof(name), "/%08X_%ux%u_p%u.raw", at, (f[2] & 0x1FFF) + 1, h, pitch);
            if (FILE* o = std::fopen((dump + name).c_str(), "wb")) {
              std::fwrite(reinterpret_cast<const uint8_t*>(NbaGuestBase()) + 0xA0000000ull + at, 1, size_t(pitch) * h * 4, o);
              std::fclose(o);
            }
          }
        }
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
  if (!g_drop_vs.empty() && g_drop_vs.count(uint32_t(d.vertex_shader_hash >> 32))) return Action::kDrop;
  // The arena's people - the crowd, the scorers, the benches, the cheerleaders, the mascot - in
  // five shaders (near and far ones; found by dropping each): gone for an empty arena
  // (the street court only with our pass drawing: it puts in what the arena's dropping leaves)
  const bool street = NbaLiveStreetCourt() && NbaLiveRenderPassMode() != 0;
  if (street || NbaLiveHideCrowd()) {
    static constexpr uint32_t kCrowd[] = {0xE80F6600u, 0x0F4B4A24u, 0x9F7E7E83u, 0x88483995u, 0xA69F7C32u};
    const uint32_t vs = uint32_t(d.vertex_shader_hash >> 32);
    for (uint32_t h : kCrowd)
      if (vs == h) return Action::kDrop;
  }
  // The street court: the arena's shell (stands, seats, stairs, boards, scoreboards, signs) and
  // the boards' LED digits gone too - the floor and the hoops stay
  // Each screen tile starts with the floor: the court's scenery (the scene's first items: the
  // backdrop, the fence) goes in just before it, under all the game draws there
  static bool last_floor = false;
  const bool floor = uint32_t(d.vertex_shader_hash >> 32) == 0x3EAAD5E3u;
  const bool floor_start = floor && !last_floor;
  last_floor = floor;
  if (street) {
    // the shell, the boards' LED digits and their frames, and in the floor's reflection (drawn
    // into a texture of its own after the screen tiles) the shell, boards and crowd reflected
    static constexpr uint32_t kArena[] = {
        0xDD5D867Bu, 0xE9D65B84u, 0xA1D9C0A4u, 0xF9BC958Eu,                            // the world
        0x8AE687B1u, 0x085EB870u, 0x9235E0CDu, 0x45B78A6Cu, 0xBD4433CFu, 0xFDE61BE2u,  // its reflection
        0x501AF562u, 0x0C5F8723u,
        0x45934E1Du,  // the sidelines' lettering
    };
    const uint32_t vs = uint32_t(d.vertex_shader_hash >> 32);
    for (uint32_t h : kArena)
      if (vs == h) return Action::kDrop;
    if (vs == 0x8990886Eu && !NbaLiveNeonCourt()) return Action::kDrop;   // the nets: the street court's are chains
    // our floor (asphalt) in place of the game's: its first draw in a tile draws the scenery there,
    // the rest are dropped
    if (NbaCourtOwnFloor()) {
      if (floor_start) return Action::kFirstInstead;
      if (floor) return Action::kDrop;
    }
    if (floor_start) return Action::kFirstBefore;
  }
  return Players(d);
}

}  // namespace

std::vector<NbaPlayerDraws> NbaPlayerDrawsSeen() {
  std::lock_guard<std::mutex> g(g_seen_lock);
  std::vector<NbaPlayerDraws> out;
  for (const auto& [k, l] : g_player_draws) out.push_back(l);
  return out;
}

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
  std::stringstream drop_vs(NbaEnv("NBAJAM_DRAW_DROP_VS"));
  for (std::string n; std::getline(drop_vs, n, ',');) {
    if (!n.empty()) g_drop_vs.insert(uint32_t(std::stoul(n.substr(0, 8), nullptr, 16)));
  }
  g_next_window = Clock::now() + std::chrono::seconds(10);
  rex::graphics::SetGuestDrawObserver(&Observe);
  REXLOG_INFO("draw hook: log {}, dropping {} index counts", g_log, g_drop.size());
}

bool NbaBallPosition(float out[3]) {
  std::lock_guard<std::mutex> g(g_ball_lock);
  if (Clock::now() - g_ball_at > std::chrono::milliseconds(250)) return false;
  std::memcpy(out, g_ball, sizeof(g_ball));
  return true;
}
