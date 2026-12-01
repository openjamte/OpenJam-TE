// NBA JAM: On Fire Edition - the F10 panel's EFFECTS page: the game's particle effects (flaming
// ball, fire trails, burning nets, ...) set off and held on at will, and extra ones (flaming
// players, smoke, meteors, ...) added to the match.
//
// Effects are described by XML in rend_misc_big.ast (FX_COMMON_PARTICLES and one file per court):
// each entity (the ball, "bounce1".."bounce4" - the players - the stanchions, the world) gets
// lists of <particleEffect>s, each turned on and off by named events (BALL_FIRE_ON,
// TURBOTRAIL_ON, ...) and placed on a bone. An event's id is FNV-1 of its name (sub_8238DDF8).
//
// At run time one effect object takes all of a match's events: sub_822819F0(fx, event, index,
// blend[3], colour[4], flag) finds the event in its table - sorted 40-byte entries at
// [fx+12, fx+16), the id at +0 - and marks it to happen for the index'th entity that has it
// (byte +8+index = 1). For events every player has, the index is the HUD order (0 and 1 the
// left side). The colour is ignored by effects whose XML has no <colouroverride>. This hooks
// sub_822819F0 to learn the object (and to drop the game's own "off" events for effects held
// on), and calls it from the pad hook - a game thread - to fire events.
//
// Extra effects. The XML is read straight from the archive's text, element by element
// (sub_82287B48), at every match load. When the reader reports the root element nothing after
// it has been read, so the text is minified in place (comments and whitespace between tags:
// ~6.8 KB of 16 KB) and the room that frees takes our entries, padded with spaces to the
// original length. Their events are our own (OJ_...), so only the panel fires them.
//
// Limits found the hard way (each one crashes the match load, a call through an unbuilt
// particle object):
//   - a match holds a fixed number of effect instances: the fullcourt's 122 (97 common + 25 of
//     the court's) took 20 more, not 24. Every entry in the shared player list is 4 instances,
//     so extras go in each player's own list (PlayerEffects1..4) and the total is kept to 20.
//   - only some bones work as places: Hips, Neck, Head, LeftHand, RightHand, LeftFootEnd,
//     RightFootEnd, LeftToeBase, RightToeBase, Trajectory (the floor under a player), Ball.
//     Spine*, *UpLeg, *Arm are not.
//   - the effect must be a particle effect in rend_misc_big (several FX_ names there are only
//     textures), and not all of those load in an ordinary match: fx_teamfire_vortex doesn't.
//
// NBAJAM_FX_LOG=1: every (object, event) the game triggers, once each.
// NBAJAM_FX_PARSE_LOG=1: the effect XML as the game reads it (first 400 elements).
// NBAJAM_FX_NO_EXTRAS=1: leave the XML alone.
// NBAJAM_FX_TEST="ms|EVENT[|index];..." (tests): fire EVENT on the match's effect object.

#include "effects.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <imgui.h>

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

#include "guest_base.h"
#include "host.h"
#include "player_swap.h"
#include "settings.h"
#include "stat_store.h"

namespace {

constexpr uint32_t kTrigger = 0x822819F0;   // (fx, event, index, blend*, colour*, flag)
constexpr uint64_t kImageBase = 0x82000000ull;
constexpr uint64_t kImageSize = 0xC50000ull;
constexpr uint64_t kCodeBase = 0x82200000ull;
constexpr int kPlayers = 4;
constexpr int kBudget = 20;   // extra effect instances a match takes (see above)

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
void StoreF(uint32_t a, float f) {
  uint32_t v;
  std::memcpy(&v, &f, 4);
  Store32(a, v);
}
bool Plausible(uint32_t a) { return a >= 0x40000000u && a < 0xC0000000u; }

uint32_t Fnv1(const std::string& s) {
  uint32_t h = 0x811C9DC5u;
  for (char c : s) h = (h * 0x01000193u) ^ uint8_t(c);
  return h;
}

// ---------------------------------------------------------------- what there is
struct Place {
  const char* fx;
  const char* bone;
};

// A player's look: held on while chosen (from the next match: it's added to the match).
struct LookDef {
  const char* key;     // in event names and settings
  const char* label;
  std::vector<Place> places;
  const char* trail;   // the game's own trail event to go with it (free), or null
};
const LookDef kLooks[] = {
    {"NONE", "None", {}, nullptr},
    {"FLAMES", "Flames",
     {{"fx_fire_shoe", "Head"}, {"fx_fire_shoe", "Hips"}, {"fx_fire_shoe", "LeftHand"}, {"fx_fire_shoe", "RightHand"}},
     "FIRETRAIL"},
    {"BLUE", "Blue flames",
     {{"fx_bluefire_shoe", "Head"}, {"fx_bluefire_shoe", "Hips"}, {"fx_bluefire_shoe", "LeftHand"},
      {"fx_bluefire_shoe", "RightHand"}},
     "TEAMFIRETRAIL"},
    {"BURN", "Burning body",
     {{"fx_fire_body", "Hips"}, {"fx_fire_body_shoulders", "Neck"}, {"fx_fire_body", "Head"}}, nullptr},
    {"SMOKE", "Smoking", {{"fx_smoking_player", "Hips"}}, nullptr},
    {"EMBERS", "Embers", {{"fx_embers", "Hips"}}, nullptr},
    {"RED", "Red trail", {{"fx_turbo_red", "LeftToeBase"}, {"fx_turbo_red", "RightToeBase"}}, nullptr},
    {"GREEN", "Green trail", {{"fx_turbo_green", "LeftToeBase"}, {"fx_turbo_green", "RightToeBase"}}, nullptr},
    {"PURPLE", "Purple trail", {{"fx_turbo_purple", "LeftToeBase"}, {"fx_turbo_purple", "RightToeBase"}}, nullptr},
};
constexpr int kLookCount = int(sizeof(kLooks) / sizeof(kLooks[0]));

// One-shot effects on a player (from the next match, once chosen).
struct BurstDef {
  const char* key;
  const char* label;
  Place place;
};
const BurstDef kBursts[] = {
    {"METEOR", "Meteor", {"fx_meteor_impact", "Trajectory"}},
    {"NOVA", "Fire ring", {"fx_nova_fire", "Trajectory"}},
    {"TELEPORT", "Teleport", {"fx_magic_teleport_1", "Hips"}},
    {"SPLASH", "Splash", {"fx_shove_splash_01", "Hips"}},
    {"IMPACT", "Impact", {"fx_shove_reaction", "Hips"}},
    {"GLASS", "Shatter", {"fx_glassbreak", "Head"}},
};
constexpr int kBurstCount = int(sizeof(kBursts) / sizeof(kBursts[0]));

// Extras on the ball (from the next match).
const BurstDef kBallExtras[] = {
    {"SMOKE", "Smoke", {"fx_smoking_player", "Ball"}},
    {"EMBERS", "Embers", {"fx_embers", "Ball"}},
    {"METEOR", "Meteor (button)", {"fx_meteor_impact", "Ball"}},
};
constexpr int kBallExtraCount = 3;
constexpr int kBallMeteor = 2;   // the one-shot one

// ---------------------------------------------------------------- settings and state
// The loadout: what goes into the next match.
std::atomic<int> g_look[kPlayers];       // index into kLooks
std::atomic<int> g_bursts[kPlayers];     // bits of kBursts
std::atomic<int> g_ball_extras{0};       // bits of kBallExtras
// Live: what's held on.
std::atomic<int> g_ball{0};              // 0 normal, 1 flaming, 2 blue flames, 3 turbo glow
std::atomic<bool> g_look_on[kPlayers];   // the player's look shown
std::atomic<bool> g_shoes[kPlayers];     // the game's shoe fire (and HUD flame)
std::atomic<int> g_trail[kPlayers];      // the game's trails: 0 none, 1 fire, 2 blue fire

std::mutex g_lock;
uint32_t g_fx = 0;              // this match's effect object (learnt from the game's own triggers)
bool g_match = false;           // a match's effects were read and the object is known
struct Loaded {                 // what this match's XML got
  int look[kPlayers] = {};
  int bursts[kPlayers] = {};
  int ball = 0;
} g_loaded;
// What has been fired, to fire only changes: the event id -> on.
std::vector<std::pair<uint32_t, int>> g_sent_on;   // (event, index) currently on, sent by us
std::vector<std::pair<uint32_t, int>> g_oneshots;   // asked for from the panel
bool g_resend = false;

int LookCost(int look) { return int(kLooks[std::clamp(look, 0, kLookCount - 1)].places.size()); }
int Cost(const int look[kPlayers], const int bursts[kPlayers], int ball) {
  int n = 0;
  for (int p = 0; p < kPlayers; ++p) {
    n += LookCost(look[p]);
    for (int b = 0; b < kBurstCount; ++b) n += (bursts[p] >> b) & 1;
  }
  for (int b = 0; b < kBallExtraCount; ++b) n += (ball >> b) & 1;
  return n;
}
int WantedCost() {
  int look[kPlayers], bursts[kPlayers];
  for (int p = 0; p < kPlayers; ++p) { look[p] = g_look[p]; bursts[p] = g_bursts[p]; }
  return Cost(look, bursts, g_ball_extras);
}

std::string LookEvent(int p, int look) { return "OJ_P" + std::to_string(p + 1) + "_" + kLooks[look].key; }
std::string BurstEvent(int p, int b) { return "OJ_P" + std::to_string(p + 1) + "_" + kBursts[b].key; }
std::string BallEvent(int b) { return std::string("OJ_BALL_") + kBallExtras[b].key; }

// ---------------------------------------------------------------- the effect object
std::vector<uint32_t> TableOf(uint32_t fx) {
  std::vector<uint32_t> out;
  if (!Plausible(fx)) return out;
  const uint32_t b = Load32(fx + 12), e = Load32(fx + 16);
  if (!Plausible(b) || e < b || e - b > 40 * 400 || (e - b) % 40) return out;
  for (uint32_t a = b; a < e; a += 40) out.push_back(Load32(a));
  return out;
}
bool Has(uint32_t fx, uint32_t h) {
  for (uint32_t x : TableOf(fx))
    if (x == h) return true;
  return false;
}

void Call(PPCContext& ctx, uint32_t fn) {
  PPCFunc* f = *reinterpret_cast<PPCFunc**>(Base() + kImageBase + kImageSize + (uint64_t(fn) - kCodeBase) * 2);
  if (f) f(ctx, Base());
}

// Fire event h for the index'th entity that has it (game thread).
bool Fire(PPCContext& ctx, uint32_t fx, uint32_t h, int index) {
  if (!Has(fx, h)) return false;
  const PPCContext saved = ctx;
  ctx.r1.u64 = (ctx.r1.u32 - 512) & ~0xFu;
  const uint32_t blend = ctx.r1.u32 + 256, colour = blend + 16;
  for (int i = 0; i < 3; ++i) StoreF(blend + 4 * i, 0.0f);
  for (int i = 0; i < 4; ++i) StoreF(colour + 4 * i, i == 3 ? 1.0f : 0.0f);
  ctx.r3.u64 = fx;
  ctx.r4.u64 = h;
  ctx.r5.u64 = uint32_t(index);
  ctx.r6.u64 = blend;
  ctx.r7.u64 = colour;
  ctx.r8.u64 = 0;
  Call(ctx, kTrigger);
  ctx = saved;
  return true;
}

// ---------------------------------------------------------------- the XML
std::string Entry(const std::string& event, bool continuous, const Place& at) {
  std::string x = std::string("<particleEffect name=\"") + at.fx + "\"><trigger type=\"TURN_ON\"><event msg=\"" +
                  event + (continuous ? "_ON" : "") + "\"/></trigger>";
  if (continuous) x += "<trigger type=\"TURN_OFF\"><event msg=\"" + event + "_OFF\"/></trigger>";
  return x + "<location type=\"LocBone\" name=\"" + at.bone + "\"/></particleEffect>";
}

std::string Minify(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  size_t i = 0;
  auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
  while (i < in.size()) {
    if (in.compare(i, 4, "<!--") == 0) {
      const size_t e = in.find("-->", i + 4);
      i = e == std::string::npos ? in.size() : e + 3;
      continue;
    }
    if (space(in[i])) {
      size_t j = i;
      while (j < in.size() && space(in[j])) ++j;
      const bool between_tags = !out.empty() && out.back() == '>' && j < in.size() && in[j] == '<';
      if (!between_tags && !out.empty()) out += ' ';
      i = j;
      continue;
    }
    out += in[i++];
  }
  return out;
}

bool AddTo(std::string& m, const std::string& list, const std::string& xml) {
  if (xml.empty()) return true;
  const std::string open = "<particleEffectList name=\"" + list + "\">";
  const size_t at = m.find(open);
  if (at == std::string::npos) return false;
  m.insert(at + open.size(), xml);
  return true;
}

// The root element of a particle XML was just reported; doc = its '<'.
void Inject(uint32_t doc) {
  static const std::string kEnd = "</particleSIM>";
  std::string text;
  for (uint32_t a = doc; a < doc + 0x20000; ++a) {
    const char c = char(Base()[a]);
    if (c == 0) break;
    text += c;
    if (text.size() >= kEnd.size() && text.compare(text.size() - kEnd.size(), kEnd.size(), kEnd) == 0) break;
  }
  if (text.size() < kEnd.size() || text.compare(text.size() - kEnd.size(), kEnd.size(), kEnd) != 0) return;
  if (text.find("value=\"ball\"") == std::string::npos || text.find("name=\"PlayerEffects1\"") == std::string::npos ||
      text.find("OJ_") != std::string::npos)
    return;   // not the common file (or already done)

  Loaded l;
  for (int p = 0; p < kPlayers; ++p) {
    l.look[p] = std::clamp(g_look[p].load(), 0, kLookCount - 1);
    l.bursts[p] = g_bursts[p];
  }
  l.ball = g_ball_extras;
  if (Cost(l.look, l.bursts, l.ball) > kBudget) {   // (the panel doesn't allow it; to be sure)
    l = Loaded{};
    REXLOG_WARN("fx: the effects chosen are over the match's budget; none added");
  }
  std::string m = Minify(text);
  bool ok = m.compare(0, 13, "<particleSIM>") == 0;
  for (int p = 0; p < kPlayers && ok; ++p) {
    std::string x;
    for (const Place& at : kLooks[l.look[p]].places) x += Entry(LookEvent(p, l.look[p]), true, at);
    for (int b = 0; b < kBurstCount; ++b)
      if ((l.bursts[p] >> b) & 1) x += Entry(BurstEvent(p, b), false, kBursts[b].place);
    ok = AddTo(m, "PlayerEffects" + std::to_string(p + 1), x);
  }
  std::string x;
  for (int b = 0; b < kBallExtraCount; ++b)
    if ((l.ball >> b) & 1) x += Entry(BallEvent(b), b != kBallMeteor, kBallExtras[b].place);
  ok = ok && AddTo(m, "BallEffects", x);
  if (!ok || m.size() > text.size()) {
    REXLOG_WARN("fx: couldn't add the extra effects ({} bytes for {})", m.size(), text.size());
    l = Loaded{};
  } else {
    m.insert(m.size() - kEnd.size(), std::string(text.size() - m.size(), ' '));
    std::memcpy(Base() + doc, m.data(), m.size());
    REXLOG_INFO("fx: {} extra effect(s) added to the match", Cost(l.look, l.bursts, l.ball));
  }
  std::lock_guard<std::mutex> g(g_lock);
  g_loaded = l;
}

// ---------------------------------------------------------------- holding effects on
// The game's events we hold against: its "off" for something the panel has on.
struct Held {
  uint32_t off;
  int index;
};
std::vector<Held> HeldOffs() {
  std::vector<Held> v;
  static const uint32_t ball_off[4] = {0, Fnv1("BALL_FIRE_OFF"), Fnv1("BALL_TEAMFIRE_OFF"), Fnv1("TURBO_BALL_OFF")};
  const int ball = g_ball;
  if (ball > 0 && ball < 4) v.push_back({ball_off[ball], -1});
  for (int p = 0; p < kPlayers; ++p) {
    if (g_shoes[p]) v.push_back({Fnv1("PLAYER_FIRE_OFF"), p});
    if (g_trail[p] == 1) v.push_back({Fnv1("FIRETRAIL_OFF"), p});
    if (g_trail[p] == 2) v.push_back({Fnv1("TEAMFIRETRAIL_OFF"), p});
  }
  return v;
}

// Everything that should be on now: (event name without _ON/_OFF, index).
std::vector<std::pair<std::string, int>> WantedOn(const Loaded& l) {
  std::vector<std::pair<std::string, int>> v;
  static const char* ball[4] = {nullptr, "BALL_FIRE", "BALL_TEAMFIRE", "TURBO_BALL"};
  if (g_ball > 0 && g_ball < 4) v.push_back({ball[g_ball], 0});
  for (int b = 0; b < kBallExtraCount; ++b)
    if (b != kBallMeteor && ((l.ball >> b) & 1)) v.push_back({BallEvent(b), 0});
  for (int p = 0; p < kPlayers; ++p) {
    if (g_shoes[p]) v.push_back({"PLAYER_FIRE", p});
    int trail = g_trail[p];
    if (g_look_on[p] && l.look[p] && kLooks[l.look[p]].trail && !trail)
      v.push_back({kLooks[l.look[p]].trail, p});
    if (trail == 1) v.push_back({"FIRETRAIL", p});
    if (trail == 2) v.push_back({"TEAMFIRETRAIL", p});
    if (g_look_on[p] && l.look[p]) v.push_back({LookEvent(p, l.look[p]), 0});
  }
  return v;
}
// The events whose on/off we manage (to turn off what's no longer wanted).
std::vector<std::pair<std::string, int>> Managed(const Loaded& l) {
  std::vector<std::pair<std::string, int>> v = {{"BALL_FIRE", 0}, {"BALL_TEAMFIRE", 0}, {"TURBO_BALL", 0}};
  for (int b = 0; b < kBallExtraCount; ++b)
    if (b != kBallMeteor && ((l.ball >> b) & 1)) v.push_back({BallEvent(b), 0});
  for (int p = 0; p < kPlayers; ++p) {
    v.push_back({"PLAYER_FIRE", p});
    v.push_back({"FIRETRAIL", p});
    v.push_back({"TEAMFIRETRAIL", p});
    if (l.look[p]) v.push_back({LookEvent(p, l.look[p]), 0});
  }
  return v;
}

// ---- tests
struct Step {
  uint64_t at;
  std::string event;
};
std::vector<Step> g_plan;
size_t g_plan_at = 0;
uint64_t g_plan_start = 0;

void LoadPlan() {
  static bool done = false;
  if (done) return;
  done = true;
  const std::string s = NbaEnv("NBAJAM_FX_TEST");
  size_t at = 0;
  while (at < s.size()) {
    size_t end = s.find(';', at);
    if (end == std::string::npos) end = s.size();
    const std::string step = s.substr(at, end - at);
    const size_t bar = step.find('|');
    if (bar != std::string::npos) g_plan.push_back({std::strtoull(step.c_str(), nullptr, 10), step.substr(bar + 1)});
    at = end + 1;
  }
  g_plan_start = NbaNowMs();
}

void TestStep(PPCContext& ctx, uint32_t fx) {
  LoadPlan();
  if (g_plan_at >= g_plan.size() || NbaNowMs() - g_plan_start < g_plan[g_plan_at].at) return;
  const std::string step = g_plan[g_plan_at++].event;
  std::string ev = step;
  int index = 0;
  const size_t bar = step.find('|');
  if (bar != std::string::npos) {
    ev = step.substr(0, bar);
    index = std::atoi(step.c_str() + bar + 1);
  }
  // "SET name=value" steps change the panel's settings (tests of the page's own logic).
  if (ev.rfind("SET ", 0) == 0) {
    const std::string kv = ev.substr(4);
    const size_t eq = kv.find('=');
    const std::string k = kv.substr(0, eq);
    const int v = std::atoi(kv.c_str() + eq + 1);
    if (k == "ball") g_ball = v;
    if (k.rfind("look", 0) == 0) g_look[std::atoi(k.c_str() + 4) % kPlayers] = v;
    if (k.rfind("on", 0) == 0) g_look_on[std::atoi(k.c_str() + 2) % kPlayers] = v != 0;
    if (k.rfind("shoes", 0) == 0) g_shoes[std::atoi(k.c_str() + 5) % kPlayers] = v != 0;
    if (k.rfind("trail", 0) == 0) g_trail[std::atoi(k.c_str() + 5) % kPlayers] = v;
    if (k.rfind("bursts", 0) == 0) g_bursts[std::atoi(k.c_str() + 6) % kPlayers] = v;
    if (k == "ballx") g_ball_extras = v;
    REXLOG_INFO("fx test: set {} = {}", k, v);
    return;
  }
  const bool ok = fx && Fire(ctx, fx, Fnv1(ev), index);
  REXLOG_INFO("fx test: {} index {} {}", ev, index, ok ? "fired" : "not in this match");
}

}  // namespace

// ---------------------------------------------------------------- hooks
void NbaFxTrigger(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5, PPCRegister& r6, PPCRegister& r7) {
  (void)r6;
  (void)r7;
  static const bool log = NbaEnvOn("NBAJAM_FX_LOG");
  const uint32_t fx = r3.u32, h = r4.u32;
  const int index = int(r5.u32 & 0xFFFF);
  {
    std::lock_guard<std::mutex> g(g_lock);
    if (fx != g_fx) {
      g_fx = fx;
      g_resend = true;
    }
  }
  static const uint32_t nis_end = Fnv1("NIS_END");
  if (h == nis_end) {   // after a cut scene: put ours back
    std::lock_guard<std::mutex> g(g_lock);
    g_resend = true;
  }
  for (const Held& held : HeldOffs()) {
    if (h == held.off && (held.index < 0 || held.index == index)) {
      r4.u64 = 0;   // no such event: nothing happens
      if (log) REXLOG_INFO("fx: held on against the game's off event (index {})", index);
      return;
    }
  }
  if (log) {
    static std::mutex m;
    static std::set<uint64_t> seen;
    std::lock_guard<std::mutex> g(m);
    if (seen.insert((uint64_t(fx) << 32) | h).second)
      REXLOG_INFO("fx: 0x{:08X} event {:08X} index {}", fx, h, index);
  }
}

void NbaFxParse(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5, PPCRegister& r6, PPCRegister& r7) {
  (void)r3;
  (void)r6;
  // r4 = the element's name in the text, r5 its length, r7 its attribute count.
  if (r5.u32 == 11 && Plausible(r4.u32) && std::memcmp(Base() + r4.u32, "particleSIM", 11) == 0) {
    {
      std::lock_guard<std::mutex> g(g_lock);
      g_fx = 0;   // a new match: its own effect object, learnt again
      g_match = false;
      g_sent_on.clear();
    }
    if (!NbaEnvOn("NBAJAM_FX_NO_EXTRAS")) Inject(r4.u32 - 1);
  }
  static const bool log = NbaEnvOn("NBAJAM_FX_PARSE_LOG");
  static int n = 0;
  if (!log || ++n > 400) return;
  std::string s;
  for (int i = 0; Plausible(r4.u32) && i < 60; ++i) {
    const char c = char(Base()[r4.u32 + i]);
    if (c < 32 || c > 126) break;
    s += c;
  }
  REXLOG_INFO("fx parse: '{}' ({} attributes)", s, r7.u32);
}

void NbaFxPump(PPCRegister& r3) {
  LoadPlan();   // (test times count from the start)
  PPCContext& ctx = *reinterpret_cast<PPCContext*>(&r3);
  uint32_t fx;
  Loaded l;
  {
    std::lock_guard<std::mutex> g(g_lock);
    fx = g_fx;
    l = g_loaded;
  }
  if (!fx || !NbaStatEntry("PLAYER_TURBO_METER")) return;   // not in a match
  TestStep(ctx, fx);

  std::vector<std::pair<uint32_t, int>> shots;
  bool resend;
  {
    std::lock_guard<std::mutex> g(g_lock);
    shots.swap(g_oneshots);
    resend = g_resend;
    g_resend = false;
    g_match = true;
    if (resend) g_sent_on.clear();
  }
  for (const auto& [h, index] : shots) Fire(ctx, fx, h, index);

  // On/off: fire what changed.
  static uint64_t last = 0;
  if (NbaNowMs() - last < 100 && !resend) return;
  last = NbaNowMs();
  const auto want = WantedOn(l);
  std::vector<std::pair<uint32_t, int>> sent;
  {
    std::lock_guard<std::mutex> g(g_lock);
    sent = g_sent_on;
  }
  std::vector<std::pair<uint32_t, int>> now;
  for (const auto& [name, index] : want) {
    const uint32_t on = Fnv1(name + "_ON");
    now.push_back({on, index});
    if (std::find(sent.begin(), sent.end(), std::make_pair(on, index)) == sent.end()) Fire(ctx, fx, on, index);
  }
  for (const auto& [name, index] : Managed(l)) {
    const uint32_t on = Fnv1(name + "_ON");
    const bool was = std::find(sent.begin(), sent.end(), std::make_pair(on, index)) != sent.end();
    const bool is = std::find(now.begin(), now.end(), std::make_pair(on, index)) != now.end();
    if (was && !is) Fire(ctx, fx, Fnv1(name + "_OFF"), index);
  }
  std::lock_guard<std::mutex> g(g_lock);
  g_sent_on = now;
}

// ---------------------------------------------------------------- settings and page
void NbaFxSettings(bool save) {
  int ball = g_ball, ballx = g_ball_extras;
  NbaSettingI(save, "fx.ball", ball);
  NbaSettingI(save, "fx.ball_extras", ballx);
  for (int p = 0; p < kPlayers; ++p) {
    const std::string k = "fx.p" + std::to_string(p + 1) + ".";
    int look = g_look[p], bursts = g_bursts[p], on = g_look_on[p] ? 1 : 0, shoes = g_shoes[p] ? 1 : 0,
        trail = g_trail[p];
    NbaSettingI(save, k + "look", look);
    NbaSettingI(save, k + "bursts", bursts);
    NbaSettingI(save, k + "look_on", on);
    NbaSettingI(save, k + "shoes", shoes);
    NbaSettingI(save, k + "trail", trail);
    if (!save) {
      g_look[p] = std::clamp(look, 0, kLookCount - 1);
      g_bursts[p] = bursts & ((1 << kBurstCount) - 1);
      g_look_on[p] = on != 0;
      g_shoes[p] = shoes != 0;
      g_trail[p] = std::clamp(trail, 0, 2);
    }
  }
  if (!save) {
    g_ball = std::clamp(ball, 0, 3);
    g_ball_extras = ballx & ((1 << kBallExtraCount) - 1);
    if (WantedCost() > kBudget) {   // (an edited file)
      for (int p = 0; p < kPlayers; ++p) { g_look[p] = 0; g_bursts[p] = 0; }
      g_ball_extras = 0;
    }
  }
}

void NbaFxUi() {
  bool save = false;
  Loaded l;
  bool match;
  {
    std::lock_guard<std::mutex> g(g_lock);
    l = g_loaded;
    match = g_match && g_fx;
  }
  auto shot = [](const std::string& event, int index) {
    std::lock_guard<std::mutex> g(g_lock);
    g_oneshots.push_back({Fnv1(event), index});
  };
  const float w = ImGui::GetFontSize() * 9;

  ImGui::SeparatorText("BALL");
  {
    int ball = g_ball;
    const char* names[4] = {"Normal", "Flaming", "Blue flames", "Turbo glow"};
    ImGui::SetNextItemWidth(w);
    if (ImGui::Combo("Ball##fxball", &ball, names, 4)) { g_ball = ball; save = true; }
    for (int b = 0; b < kBallExtraCount; ++b) {
      bool on = (g_ball_extras >> b) & 1;
      ImGui::SameLine();
      if (ImGui::Checkbox((std::string(kBallExtras[b].label) + "##fxbx" + std::to_string(b)).c_str(), &on)) {
        const int was = g_ball_extras;
        g_ball_extras = on ? was | (1 << b) : was & ~(1 << b);
        if (WantedCost() > kBudget) g_ball_extras = was;
        save = true;
      }
    }
    if (match && ((l.ball >> kBallMeteor) & 1)) {
      if (ImGui::Button("Meteor on the ball")) shot(BallEvent(kBallMeteor), 0);
    }
  }

  ImGui::SeparatorText("PLAYERS");
  const char* look_names[kLookCount];
  for (int i = 0; i < kLookCount; ++i) look_names[i] = kLooks[i].label;
  for (int p = 0; p < kPlayers; ++p) {
    ImGui::PushID(p);
    std::string who = NbaPlayerSwapNameOf(p);
    if (who.empty()) who = std::string(p < 2 ? "Left" : "Right") + " player " + std::to_string(p % 2 + 1);
    ImGui::TextUnformatted(who.c_str());
    bool shoes = g_shoes[p];
    if (ImGui::Checkbox("Shoe fire", &shoes)) { g_shoes[p] = shoes; save = true; }
    ImGui::SameLine();
    int trail = g_trail[p];
    const char* trails[3] = {"No trail", "Fire trail", "Blue fire trail"};
    ImGui::SetNextItemWidth(w);
    if (ImGui::Combo("##trail", &trail, trails, 3)) { g_trail[p] = trail; save = true; }
    int look = g_look[p];
    ImGui::SetNextItemWidth(w);
    if (ImGui::Combo("Look##look", &look, look_names, kLookCount)) {
      const int was = g_look[p];
      g_look[p] = look;
      if (WantedCost() > kBudget) g_look[p] = was;
      else g_look_on[p] = true;
      save = true;
    }
    ImGui::SameLine();
    bool on = g_look_on[p];
    if (ImGui::Checkbox("Show", &on)) { g_look_on[p] = on; save = true; }
    if (match && l.look[p] != g_look[p]) {
      ImGui::SameLine();
      ImGui::TextDisabled(l.look[p] ? "(now: %s)" : "(next match)", kLooks[l.look[p]].label);
    }
    // bursts: buttons for the ones in this match, choices for the next
    bool any = false;
    for (int b = 0; b < kBurstCount; ++b) {
      if (!(match && ((l.bursts[p] >> b) & 1))) continue;
      if (any) ImGui::SameLine();
      any = true;
      if (ImGui::Button(kBursts[b].label)) shot(BurstEvent(p, b), 0);
    }
    if (ImGui::TreeNode("Bursts to have")) {
      for (int b = 0; b < kBurstCount; ++b) {
        bool have = (g_bursts[p] >> b) & 1;
        if (b % 3) ImGui::SameLine();
        if (ImGui::Checkbox(kBursts[b].label, &have)) {
          const int was = g_bursts[p];
          g_bursts[p] = have ? was | (1 << b) : was & ~(1 << b);
          if (WantedCost() > kBudget) g_bursts[p] = was;
          save = true;
        }
      }
      ImGui::TreePop();
    }
    ImGui::PopID();
  }
  ImGui::TextDisabled("Looks and bursts are added as a match loads: %d of %d effect slots chosen.", WantedCost(),
                      kBudget);
  ImGui::TextDisabled("Changing them takes effect from the next match; Show and the rest are live.");

  ImGui::SeparatorText("HOOPS");
  if (!match) ImGui::TextDisabled("In a match.");
  for (int side = 0; side < 2 && match; ++side) {
    ImGui::PushID(100 + side);
    ImGui::TextUnformatted(side == 0 ? "Hoop 1" : "Hoop 2");
    ImGui::SameLine();
    if (ImGui::Button("Net on fire")) shot("NET_BURN", side);
    ImGui::SameLine();
    if (ImGui::Button("Blue")) shot("NET_BURN_BLUE", side);
    ImGui::SameLine();
    if (ImGui::Button("Net back")) shot("NET_BURN_OFF", side);
    ImGui::SameLine();
    if (ImGui::Button("Shatter the glass")) shot("GLASS_BREAK", side);
    ImGui::PopID();
  }
  (void)save;   // (saved by the settings tick, NbaFxSettings)
}
