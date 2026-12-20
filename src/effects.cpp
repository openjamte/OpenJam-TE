// NBA JAM: On Fire Edition - the F10 panel's EFFECTS page: the game's particle effects (flaming
// ball, fire trails, burning nets, ...) set off and held on at will, and extra ones (flaming
// players, smoke, power-up orbs, meteors, a boss court's light show, ...) added to the match.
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
// 6868 bytes of 16194) and the room that frees takes our entries, padded with spaces to the
// original length. Their events are our own (J...), so only the panel fires them.
//
// Limits found the hard way (each one crashes the match load, a call through an unbuilt
// particle object):
//   - a match holds a fixed number of effect instances: the fullcourt's 122 (97 common + 25 of
//     the court's) took 20 more, not 24. Every entry in the shared player list is 4 instances,
//     so extras go in each player's own list (PlayerEffects1..4). Dropping the shared list's six
//     floor reflections (of the turbo and fire trails: 24 instances, 1663 bytes) makes room for
//     24 more.
//   - only some bones work as places: Hips, Neck, Head, LeftHand, RightHand, LeftFootEnd,
//     RightFootEnd, LeftToeBase, RightToeBase, Trajectory (the floor under a player), Ball.
//     Spine*, *UpLeg, *Arm are not.
//   - the effect must be a particle effect in rend_misc_big (several FX_ names there are only
//     textures), and not all of those load in an ordinary match: fx_teamfire_vortex doesn't.
//
// NBAJAM_FX_LOG=1: every (object, event) the game triggers, once each; =all: every time.
// NBAJAM_FX_PARSE_LOG=1: the effect XML as the game reads it (first 400 elements).
// NBAJAM_FX_NO_EXTRAS=1: leave the XML alone.
// NBAJAM_FX_TEST="ms|EVENT[|index];ms|SET key=value;..." (tests).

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
constexpr int kSlots = 20;            // extra effect instances a match takes (see above)
constexpr int kReflectionSlots = 10;  // ... and more without the trails' floor reflections (24 freed; 30 in all is what's been tried in every mix)
constexpr int kRoom = 6868 - 100;     // bytes for our XML (with a margin)
constexpr int kReflectionRoom = 1663;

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
  const char* bone;   // null: LocWorld
};

// Held on while ticked (added to the match as it loads).
struct LookDef {
  const char* key;     // two letters, in event names
  const char* label;
  std::vector<Place> places;
  const char* trail;   // the game's own trail event to go with it (free), or null
};
const LookDef kLooks[] = {
    {"FL", "Flames",
     {{"fx_fire_shoe", "Head"}, {"fx_fire_shoe", "Hips"}, {"fx_fire_shoe", "LeftHand"}, {"fx_fire_shoe", "RightHand"}},
     "FIRETRAIL"},
    {"BF", "Blue flames",
     {{"fx_bluefire_shoe", "Head"}, {"fx_bluefire_shoe", "Hips"}, {"fx_bluefire_shoe", "LeftHand"},
      {"fx_bluefire_shoe", "RightHand"}},
     "TEAMFIRETRAIL"},
    {"BB", "Burning body", {{"fx_fire_body", "Hips"}, {"fx_fire_body_shoulders", "Neck"}, {"fx_fire_body", "Head"}}, nullptr},
    {"SM", "Smoking", {{"fx_smoking_player", "Hips"}}, nullptr},
    {"EM", "Embers", {{"fx_embers", "Hips"}}, nullptr},
    {"FT", "Floor fire trail (Wade)", {{"fx_fire_trail", "Trajectory"}}, nullptr},
    {"BT", "Blue floor trail (Paul)", {{"fx_fire_trail_blue", "Trajectory"}}, nullptr},
    {"RT", "Red trail", {{"fx_turbo_red", "LeftToeBase"}, {"fx_turbo_red", "RightToeBase"}}, nullptr},
    {"GT", "Green trail", {{"fx_turbo_green", "LeftToeBase"}, {"fx_turbo_green", "RightToeBase"}}, nullptr},
    {"PT", "Purple trail", {{"fx_turbo_purple", "LeftToeBase"}, {"fx_turbo_purple", "RightToeBase"}}, nullptr},
    {"OQ", "Speed orb", {{"fx_powerup_quick", "Hips"}}, nullptr},
    {"OP", "Power orb", {{"fx_powerup_power", "Hips"}}, nullptr},
    {"OA", "Accuracy orb", {{"fx_powerup_accuracy", "Hips"}}, nullptr},
    {"OR", "Rubber orb", {{"fx_powerup_rubber", "Hips"}}, nullptr},
    {"OS", "Shrink orb", {{"fx_powerup_shrink", "Hips"}}, nullptr},
};
constexpr int kLookCount = int(sizeof(kLooks) / sizeof(kLooks[0]));

// One-shot effects (added to the match as it loads; a button fires one).
struct BurstDef {
  const char* key;
  const char* label;
  Place place;
};
const BurstDef kBursts[] = {
    {"MT", "Meteor (Bird)", {"fx_meteor_impact", "Trajectory"}},
    {"NV", "Fire ring (Dr J)", {"fx_nova_fire", "Trajectory"}},
    {"TP", "Teleport (Magic)", {"fx_magic_teleport_1", "Hips"}},
    {"IM", "Shove (Malone)", {"fx_shove_reaction", "Hips"}},
    {"CH", "Chalk (LeBron)", {"fx_lebron_chalk", "Trajectory"}},
    {"SP", "Splash", {"fx_shove_splash_01", "Hips"}},
    {"GL", "Shatter", {"fx_glassbreak", "Head"}},
    {"GF", "Shatter at feet", {"fx_glassbreak", "Trajectory"}},
    {"GH", "Shatter in hand", {"fx_glassbreak", "RightHand"}},
};
constexpr int kBurstCount = int(sizeof(kBursts) / sizeof(kBursts[0]));

struct BallDef {
  const char* key;
  const char* label;
  Place place;
  bool continuous;
};
const BallDef kBallExtras[] = {
    {"SM", "Smoke", {"fx_smoking_player", "Ball"}, true},
    {"EM", "Embers", {"fx_embers", "Ball"}, true},
    {"PO", "Power orb", {"fx_powerup_power", "Ball"}, true},
    {"MT", "Meteor", {"fx_meteor_impact", "Ball"}, false},
    {"FI", "Fire", {"fx_fire_shoe", "Ball"}, true},
    {"GL", "Shatter", {"fx_glassbreak", "Ball"}, false},
    {"NV", "Fire ring", {"fx_nova_fire", "Ball"}, false},
    {"SP", "Splash", {"fx_shove_splash_01", "Ball"}, false},
    {"TP", "Teleport", {"fx_magic_teleport_1", "Ball"}, false},
};
constexpr int kBallExtraCount = int(sizeof(kBallExtras) / sizeof(kBallExtras[0]));

// A boss court's light show (lasers, fog, glares), on any court. Placed for the half court.
struct ShowDef {
  const char* label;
  const char* name;   // fx_hc_<name>_glares / _fog / _laser
};
const ShowDef kShows[] = {
    {"None", ""},         {"Jordan", "jordan"}, {"Bird", "bird"},   {"Magic", "magic"},
    {"Dr J", "dr_j"},     {"Kobe", "kobe"},     {"Shaq", "shaq"},   {"LeBron", "james"},
    {"Wade", "wade"},     {"Paul", "paul"},     {"Malone", "malone"}, {"Ming", "ming"},
    {"21", "21"},         {"Domination", "dom"}, {"Elimination", "elim"},
};
constexpr int kShowCount = int(sizeof(kShows) / sizeof(kShows[0]));

// ---------------------------------------------------------------- settings and state
// Ticked: added to the next match, and shown (live) while ticked.
std::atomic<int> g_looks[kPlayers];      // bits of kLooks
std::atomic<int> g_bursts[kPlayers];     // bits of kBursts
std::atomic<int> g_ball_extras{0};       // bits of kBallExtras
std::atomic<int> g_show{0};              // index into kShows
std::atomic<bool> g_show_on{true};
std::atomic<bool> g_no_reflections{false};
// The ticked one-shots (bursts, the ball's) go off by themselves this often; 0: only by hand.
constexpr int kRepeats = 5;
const int kRepeatMs[kRepeats] = {0, 500, 1000, 2000, 5000};
const char* kRepeatNames[kRepeats] = {"Off (Go buttons)", "Every 0.5 s", "Every second", "Every 2 s", "Every 5 s"};
std::atomic<int> g_repeat{2};            // index into kRepeatMs
// The game's own, live.
std::atomic<int> g_ball{0};              // 0 normal, 1 flaming, 2 blue flames, 3 turbo glow
std::atomic<bool> g_shoes[kPlayers];     // shoe fire (and the name bar's)
std::atomic<int> g_trail[kPlayers];      // 0 none, 1 fire, 2 blue fire
// What the events that went through say is on, per HUD slot (bits: 1 shoe fire, 2 fire trail,
// 4 team fire trail) - the game's on fire, and the panel's
std::atomic<int> g_burning[kPlayers];

std::mutex g_lock;
uint32_t g_fx = 0;              // this match's effect object (learnt from the game's own triggers)
bool g_match = false;           // in a match, the object known
struct Choice {                 // what goes (or went) into a match
  int looks[kPlayers] = {};
  int bursts[kPlayers] = {};
  int ball = 0;
  int show = 0;
  bool no_reflections = false;
} g_loaded;                     // this match's
std::vector<std::pair<uint32_t, int>> g_sent_on;   // (event, index) on, as we sent them
std::vector<std::pair<uint32_t, int>> g_oneshots;   // asked for from the panel
bool g_resend = false;

Choice Wanted() {
  Choice c;
  for (int p = 0; p < kPlayers; ++p) { c.looks[p] = g_looks[p]; c.bursts[p] = g_bursts[p]; }
  c.ball = g_ball_extras;
  c.show = std::clamp(g_show.load(), 0, kShowCount - 1);
  c.no_reflections = g_no_reflections;
  return c;
}

std::string LookEvent(int p, int i) { return "J" + std::to_string(p + 1) + kLooks[i].key; }
std::string BurstEvent(int p, int i) { return "J" + std::to_string(p + 1) + "X" + kBursts[i].key; }
std::string BallEvent(int i) { return std::string("JB") + kBallExtras[i].key; }
const char* kShowEvent = "JSHOW";

// ---------------------------------------------------------------- the XML
std::string Entry(const std::string& event, bool continuous, const Place& at) {
  std::string x = std::string("<particleEffect name=\"") + at.fx + "\"><trigger type=\"TURN_ON\"><event msg=\"" +
                  event + (continuous ? "_ON" : "") + "\"/></trigger>";
  if (continuous) x += "<trigger type=\"TURN_OFF\"><event msg=\"" + event + "_OFF\"/></trigger>";
  x += at.bone ? std::string("<location type=\"LocBone\" name=\"") + at.bone + "\"/>" : "<location type=\"LocWorld\"/>";
  return x + "</particleEffect>";
}

// Our XML for one list ("PlayerEffects1".."4", "BallEffects"); counts instances into *n.
std::string ListXml(const Choice& c, const std::string& list, int* n) {
  std::string x;
  auto add = [&](const std::string& e, bool cont, const Place& at) { x += Entry(e, cont, at); ++*n; };
  if (list == "BallEffects") {
    for (int i = 0; i < kBallExtraCount; ++i)
      if ((c.ball >> i) & 1) add(BallEvent(i), kBallExtras[i].continuous, kBallExtras[i].place);
    return x;
  }
  if (list == "JShow") {
    if (c.show > 0) {
      static std::string names[kShowCount][3];
      for (int k = 0; k < 3; ++k) {
        static const char* part[3] = {"_glares", "_fog", "_laser"};
        names[c.show][k] = std::string("fx_hc_") + kShows[c.show].name + part[k];
        add(kShowEvent, true, Place{names[c.show][k].c_str(), nullptr});
      }
    }
    return x;
  }
  const int p = list.back() - '1';
  if (p < 0 || p >= kPlayers) return x;
  for (int i = 0; i < kLookCount; ++i)
    if ((c.looks[p] >> i) & 1)
      for (const Place& at : kLooks[i].places) add(LookEvent(p, i), true, at);
  for (int i = 0; i < kBurstCount; ++i)
    if ((c.bursts[p] >> i) & 1) add(BurstEvent(p, i), false, kBursts[i].place);
  return x;
}

const char* kLists[] = {"PlayerEffects1", "PlayerEffects2", "PlayerEffects3", "PlayerEffects4", "BallEffects", "JShow"};
// The light show's list and its assignment to the world (as the court files do it).
const char* kShowList = "<particleEffectList name=\"JShow\"></particleEffectList>";
const char* kShowAssign = "<assign type=\"World\"><effectList value=\"JShow\"/></assign>";

void Measure(const Choice& c, int* slots, int* bytes) {
  *slots = 0;
  *bytes = 0;
  for (const char* l : kLists) *bytes += int(ListXml(c, l, slots).size());
  if (c.show > 0) *bytes += int(std::strlen(kShowList) + std::strlen(kShowAssign));
}
int SlotLimit(const Choice& c) { return kSlots + (c.no_reflections ? kReflectionSlots : 0); }
int ByteLimit(const Choice& c) { return kRoom + (c.no_reflections ? kReflectionRoom : 0); }
bool Fits(const Choice& c) {
  int s, b;
  Measure(c, &s, &b);
  return s <= SlotLimit(c) && b <= ByteLimit(c);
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

// Take the floor-reflection effects out of the shared player list.
void DropReflections(std::string& m) {
  const std::string open = "<particleEffectList name=\"CommonPlayerEffects\">";
  size_t at = m.find(open);
  if (at == std::string::npos) return;
  size_t end = m.find("</particleEffectList>", at);
  at += open.size();
  while (at < end) {
    const size_t s = m.find("<particleEffect ", at);
    if (s == std::string::npos || s >= end) break;
    const size_t e = m.find("</particleEffect>", s);
    if (e == std::string::npos || e > end) break;
    const size_t stop = e + std::strlen("</particleEffect>");
    if (m.substr(s, stop - s).find("<reflection value=\"true\"/>") != std::string::npos) {
      m.erase(s, stop - s);
      end -= stop - s;
      at = s;
    } else {
      at = stop;
    }
  }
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
    const char ch = char(Base()[a]);
    if (ch == 0) break;
    text += ch;
    if (text.size() >= kEnd.size() && text.compare(text.size() - kEnd.size(), kEnd.size(), kEnd) == 0) break;
  }
  if (text.size() < kEnd.size() || text.compare(text.size() - kEnd.size(), kEnd.size(), kEnd) != 0) return;
  if (text.find("value=\"ball\"") == std::string::npos || text.find("name=\"PlayerEffects1\"") == std::string::npos ||
      text.find("\"J1") != std::string::npos)
    return;   // not the common file (or already done)

  Choice c = Wanted();
  if (!Fits(c)) {   // (the panel doesn't allow it; to be sure)
    REXLOG_WARN("fx: the effects chosen don't fit the match; none added");
    c = Choice{};
  }
  std::string m = Minify(text);
  if (c.no_reflections) DropReflections(m);
  bool ok = m.compare(0, 13, "<particleSIM>") == 0;
  if (ok && c.show > 0) {
    const size_t a = m.find("<particleAssignment>");
    const size_t e = m.find("</particleSIM>");
    ok = a != std::string::npos && e != std::string::npos;
    if (ok) {
      m.insert(e, kShowList);
      m.insert(a + std::strlen("<particleAssignment>"), kShowAssign);
    }
  }
  int n = 0;
  for (const char* l : kLists) ok = ok && AddTo(m, l, ListXml(c, l, &n));
  if (!ok || m.size() > text.size()) {
    REXLOG_WARN("fx: couldn't add the extra effects ({} bytes for {})", m.size(), text.size());
    c = Choice{};
  } else {
    m.insert(m.size() - kEnd.size(), std::string(text.size() - m.size(), ' '));
    std::memcpy(Base() + doc, m.data(), m.size());
    REXLOG_INFO("fx: {} extra effect(s) added to the match{}", n,
                c.no_reflections ? " (trail reflections taken out)" : "");
  }
  std::lock_guard<std::mutex> g(g_lock);
  g_loaded = c;
}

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

// ---------------------------------------------------------------- holding effects on
struct Held {
  uint32_t off;
  int index;   // -1: any
};
std::vector<Held> HeldOffs() {
  std::vector<Held> v;
  static const uint32_t ball_off[4] = {0, Fnv1("BALL_FIRE_OFF"), Fnv1("BALL_TEAMFIRE_OFF"), Fnv1("TURBO_BALL_OFF")};
  static const uint32_t shoes_off = Fnv1("PLAYER_FIRE_OFF"), fire_off = Fnv1("FIRETRAIL_OFF"),
                        blue_off = Fnv1("TEAMFIRETRAIL_OFF");
  const int ball = g_ball;
  if (ball > 0 && ball < 4) v.push_back({ball_off[ball], -1});
  for (int p = 0; p < kPlayers; ++p) {
    if (g_shoes[p]) v.push_back({shoes_off, p});
    if (g_trail[p] == 1) v.push_back({fire_off, p});
    if (g_trail[p] == 2) v.push_back({blue_off, p});
  }
  return v;
}

// What should be on now (event name without _ON/_OFF, index); what we turn on and off at all.
std::vector<std::pair<std::string, int>> WantedOn(const Choice& l) {
  std::vector<std::pair<std::string, int>> v;
  static const char* ball[4] = {nullptr, "BALL_FIRE", "BALL_TEAMFIRE", "TURBO_BALL"};
  if (g_ball > 0 && g_ball < 4) v.push_back({ball[g_ball], 0});
  const int bx = l.ball & g_ball_extras;
  for (int i = 0; i < kBallExtraCount; ++i)
    if (kBallExtras[i].continuous && ((bx >> i) & 1)) v.push_back({BallEvent(i), 0});
  if (l.show > 0 && l.show == g_show && g_show_on) v.push_back({kShowEvent, 0});
  for (int p = 0; p < kPlayers; ++p) {
    if (g_shoes[p]) v.push_back({"PLAYER_FIRE", p});
    const int looks = l.looks[p] & g_looks[p];
    int trail = g_trail[p];
    for (int i = 0; i < kLookCount; ++i) {
      if (!((looks >> i) & 1)) continue;
      v.push_back({LookEvent(p, i), 0});
      if (kLooks[i].trail && !trail) trail = std::string(kLooks[i].trail) == "FIRETRAIL" ? 1 : 2;
    }
    if (trail == 1) v.push_back({"FIRETRAIL", p});
    if (trail == 2) v.push_back({"TEAMFIRETRAIL", p});
  }
  return v;
}
std::vector<std::pair<std::string, int>> Managed(const Choice& l) {
  std::vector<std::pair<std::string, int>> v = {{"BALL_FIRE", 0}, {"BALL_TEAMFIRE", 0}, {"TURBO_BALL", 0}};
  for (int i = 0; i < kBallExtraCount; ++i)
    if (kBallExtras[i].continuous && ((l.ball >> i) & 1)) v.push_back({BallEvent(i), 0});
  if (l.show > 0) v.push_back({kShowEvent, 0});
  for (int p = 0; p < kPlayers; ++p) {
    v.push_back({"PLAYER_FIRE", p});
    v.push_back({"FIRETRAIL", p});
    v.push_back({"TEAMFIRETRAIL", p});
    for (int i = 0; i < kLookCount; ++i)
      if ((l.looks[p] >> i) & 1) v.push_back({LookEvent(p, i), 0});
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
  if (g_plan_at >= g_plan.size() || NbaNowMs() - g_plan_start < g_plan[g_plan_at].at) return;
  const std::string step = g_plan[g_plan_at++].event;
  std::string ev = step;
  int index = 0;
  const size_t bar = step.find('|');
  if (bar != std::string::npos) {
    ev = step.substr(0, bar);
    index = std::atoi(step.c_str() + bar + 1);
  }
  if (ev.rfind("SET ", 0) == 0) {   // "SET key=value": the panel's settings (keys as in the ini)
    const std::string kv = ev.substr(4);
    const size_t eq = kv.find('=');
    const std::string k = kv.substr(0, eq);
    const int v = std::atoi(kv.c_str() + eq + 1);
    const int p = (k.size() > 1 ? k.back() - '1' : 0) & 3;
    if (k == "ball") g_ball = v;
    if (k == "ball_extras") g_ball_extras = v;
    if (k.rfind("bursts", 0) == 0) g_bursts[p] = v;
    if (k == "show_on") g_show_on = v != 0;
    if (k.rfind("looks", 0) == 0) g_looks[p] = v;
    if (k.rfind("shoes", 0) == 0) g_shoes[p] = v != 0;
    if (k.rfind("trail", 0) == 0) g_trail[p] = v;
    REXLOG_INFO("fx test: set {} = {}", k, v);
    return;
  }
  const bool ok = fx && Fire(ctx, fx, Fnv1(ev), index);
  REXLOG_INFO("fx test: {} index {} {} (the match has {} events)", ev, index, ok ? "fired" : "not in this match",
              TableOf(fx).size());
}

}  // namespace

// ---------------------------------------------------------------- hooks
void NbaFxTrigger(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5, PPCRegister& r6, PPCRegister& r7) {
  (void)r6;
  (void)r7;
  static const bool log = NbaEnvOn("NBAJAM_FX_LOG");
  const uint32_t fx = r3.u32, h = r4.u32;
  const int index = int(r5.u32 & 0xFFFF);
  static const uint32_t nis_end = Fnv1("NIS_END");
  {
    std::lock_guard<std::mutex> g(g_lock);
    if (fx != g_fx) {
      g_fx = fx;
      g_resend = true;
      for (auto& b : g_burning) b = 0;   // a new match
    }
    if (h == nis_end) g_resend = true;   // after a cut scene: put ours back
  }
  for (const Held& held : HeldOffs()) {
    if (h == held.off && (held.index < 0 || held.index == index)) {
      r4.u64 = 0;   // no such event: nothing happens
      if (log) REXLOG_INFO("fx: held on against the game's off event (index {})", index);
      return;
    }
  }
  {   // who is on fire
    static const uint32_t ev[3][2] = {{Fnv1("PLAYER_FIRE_ON"), Fnv1("PLAYER_FIRE_OFF")},
                                      {Fnv1("FIRETRAIL_ON"), Fnv1("FIRETRAIL_OFF")},
                                      {Fnv1("TEAMFIRETRAIL_ON"), Fnv1("TEAMFIRETRAIL_OFF")}};
    for (int i = 0; i < 3; ++i)
      if (index >= 0 && index < kPlayers && (h == ev[i][0] || h == ev[i][1])) {
        if (h == ev[i][0]) g_burning[index] |= 1 << i;
        else g_burning[index] &= ~(1 << i);
        if (log) REXLOG_INFO("fx: slot {} burning {}", index, g_burning[index].load());
      }
  }
  if (log) {
    static std::mutex m;
    static std::set<uint64_t> seen;
    std::lock_guard<std::mutex> g(m);
    static const bool all = NbaEnv("NBAJAM_FX_LOG") == "all";   // every one, not once each
    if (seen.insert((uint64_t(fx) << 32) | h).second || all)
      REXLOG_INFO("fx: 0x{:08X} event {:08X} index {}", fx, h, index);
  }
}

int NbaFxFireOf(int stat_id) {
  if (stat_id < 0 || stat_id >= kPlayers) return 0;
  const int b = g_burning[stat_id];
  return (b & 4) ? 2 : b ? 1 : 0;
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
  Choice l;
  {
    std::lock_guard<std::mutex> g(g_lock);
    fx = g_fx;
    l = g_loaded;
  }
  if (!fx || !NbaStatEntry("PLAYER_TURBO_METER")) {   // not in a match
    std::lock_guard<std::mutex> g(g_lock);
    g_match = false;
    return;
  }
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

  // The ticked one-shots, again and again (those in this match and still ticked).
  if (const int every = kRepeatMs[std::clamp(g_repeat.load(), 0, kRepeats - 1)]) {
    static uint64_t last_repeat = 0;
    if (NbaNowMs() - last_repeat >= uint64_t(every)) {
      last_repeat = NbaNowMs();
      for (int p = 0; p < kPlayers; ++p)
        for (int i = 0; i < kBurstCount; ++i)
          if ((l.bursts[p] >> i) & (g_bursts[p] >> i) & 1) Fire(ctx, fx, Fnv1(BurstEvent(p, i)), 0);
      for (int i = 0; i < kBallExtraCount; ++i)
        if (!kBallExtras[i].continuous && ((l.ball >> i) & (g_ball_extras >> i) & 1))
          Fire(ctx, fx, Fnv1(BallEvent(i)), 0);
    }
  }

  static uint64_t last = 0;
  if (NbaNowMs() - last < 100 && !resend) return;
  last = NbaNowMs();
  std::vector<std::pair<uint32_t, int>> sent;
  {
    std::lock_guard<std::mutex> g(g_lock);
    sent = g_sent_on;
  }
  auto in = [](const std::vector<std::pair<uint32_t, int>>& v, uint32_t h, int i) {
    return std::find(v.begin(), v.end(), std::make_pair(h, i)) != v.end();
  };
  std::vector<std::pair<uint32_t, int>> now;
  for (const auto& [name, index] : WantedOn(l)) {
    const uint32_t on = Fnv1(name + "_ON");
    now.push_back({on, index});
    if (!in(sent, on, index)) Fire(ctx, fx, on, index);
  }
  for (const auto& [name, index] : Managed(l)) {
    const uint32_t on = Fnv1(name + "_ON");
    if (in(sent, on, index) && !in(now, on, index)) Fire(ctx, fx, Fnv1(name + "_OFF"), index);
  }
  std::lock_guard<std::mutex> g(g_lock);
  g_sent_on = now;
}

// ---------------------------------------------------------------- settings and page
void NbaFxSettings(bool save) {
  int ball = g_ball, ballx = g_ball_extras, show = g_show, show_on = g_show_on ? 1 : 0,
      norefl = g_no_reflections ? 1 : 0;
  NbaSettingI(save, "fx.ball", ball);
  NbaSettingI(save, "fx.ball_extras", ballx);
  NbaSettingI(save, "fx.show", show);
  NbaSettingI(save, "fx.show_on", show_on);
  NbaSettingI(save, "fx.no_reflections", norefl);
  int repeat = g_repeat;
  NbaSettingI(save, "fx.repeat", repeat);
  if (!save) g_repeat = std::clamp(repeat, 0, kRepeats - 1);
  for (int p = 0; p < kPlayers; ++p) {
    const std::string k = "fx.p" + std::to_string(p + 1) + ".";
    int looks = g_looks[p], bursts = g_bursts[p], shoes = g_shoes[p] ? 1 : 0, trail = g_trail[p];
    NbaSettingI(save, k + "looks", looks);
    NbaSettingI(save, k + "bursts", bursts);
    NbaSettingI(save, k + "shoes", shoes);
    NbaSettingI(save, k + "trail", trail);
    if (!save) {
      g_looks[p] = looks & ((1 << kLookCount) - 1);
      g_bursts[p] = bursts & ((1 << kBurstCount) - 1);
      g_shoes[p] = shoes != 0;
      g_trail[p] = std::clamp(trail, 0, 2);
    }
  }
  if (!save) {
    g_ball = std::clamp(ball, 0, 3);
    g_ball_extras = ballx & ((1 << kBallExtraCount) - 1);
    g_show = std::clamp(show, 0, kShowCount - 1);
    g_show_on = show_on != 0;
    g_no_reflections = norefl != 0;
    if (!Fits(Wanted())) {   // (an edited file)
      for (int p = 0; p < kPlayers; ++p) { g_looks[p] = 0; g_bursts[p] = 0; }
      g_ball_extras = 0;
      g_show = 0;
    }
  }
}

namespace {

// Change one bit of an atomic set, if what's chosen then still fits.
bool Toggle(std::atomic<int>& bits, int bit, bool on) {
  const int was = bits;
  bits = on ? was | (1 << bit) : was & ~(1 << bit);
  if (on && !Fits(Wanted())) {
    bits = was;
    return false;
  }
  return true;
}

}  // namespace

void NbaFxShoot(const std::string& event, int index) {
  std::lock_guard<std::mutex> g(g_lock);
  g_oneshots.push_back({Fnv1(event), index});
}

void NbaFxUi() {
  Choice l;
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
  // A ticked box whose effect isn't in this match yet gets a "*".
  auto pending = [&](bool want, bool loaded) {
    if (match && want && !loaded) {
      ImGui::SameLine(0, 2);
      ImGui::TextDisabled("*");
    }
  };
  const float w = ImGui::GetFontSize() * 9;
  std::string names[kPlayers];
  for (int p = 0; p < kPlayers; ++p) {
    names[p] = NbaPlayerSwapNameOf(p);
    if (names[p].empty()) names[p] = std::string(p < 2 ? "Left " : "Right ") + std::to_string(p % 2 + 1);
    if (names[p].size() > 10) names[p].resize(10);
  }

  ImGui::TextDisabled("The game's own effects.");
  ImGui::SeparatorText("BALL");
  {
    int ball = g_ball;
    const char* modes[4] = {"Normal", "Flaming", "Blue flames", "Turbo glow"};
    ImGui::SetNextItemWidth(w);
    if (ImGui::Combo("Ball##fxball", &ball, modes, 4)) g_ball = ball;
    for (int i = 0; i < kBallExtraCount; ++i) {
      bool on = (g_ball_extras >> i) & 1;
      if (i % 5 != 0) ImGui::SameLine();
      if (ImGui::Checkbox((std::string(kBallExtras[i].label) + "##bx" + std::to_string(i)).c_str(), &on))
        Toggle(g_ball_extras, i, on);
      pending(on, (l.ball >> i) & 1);
    }
    bool first = true;
    for (int i = 0; i < kBallExtraCount; ++i)
      if (!kBallExtras[i].continuous && match && ((l.ball >> i) & 1)) {
        if (first) ImGui::TextUnformatted("On the ball now:");
        ImGui::SameLine();
        first = false;
        if (ImGui::Button((std::string(kBallExtras[i].label) + "##bgo" + std::to_string(i)).c_str())) shot(BallEvent(i), 0);
      }
  }

  {
    int r = g_repeat;
    ImGui::SetNextItemWidth(w);
    if (ImGui::Combo("Ticked one-shots go off##fxrepeat", &r, kRepeatNames, kRepeats)) g_repeat = r;
  }

  ImGui::SeparatorText("PLAYERS");
  const ImGuiTableFlags tf = ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg;
  if (ImGui::BeginTable("##fxgame", kPlayers + 1, tf)) {
    ImGui::TableSetupColumn("");
    for (int p = 0; p < kPlayers; ++p) ImGui::TableSetupColumn(names[p].c_str());
    ImGui::TableHeadersRow();
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::TextUnformatted("Shoe fire");
    for (int p = 0; p < kPlayers; ++p) {
      ImGui::TableNextColumn();
      bool on = g_shoes[p];
      if (ImGui::Checkbox(("##shoes" + std::to_string(p)).c_str(), &on)) g_shoes[p] = on;
    }
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::TextUnformatted("Trail");
    for (int p = 0; p < kPlayers; ++p) {
      ImGui::TableNextColumn();
      int t = g_trail[p];
      const char* trails[3] = {"-", "Fire", "Blue"};
      ImGui::SetNextItemWidth(ImGui::GetFontSize() * 4.5f);
      if (ImGui::Combo(("##trail" + std::to_string(p)).c_str(), &t, trails, 3)) g_trail[p] = t;
    }
    for (int i = 0; i < kLookCount; ++i) {
      ImGui::TableNextRow();
      ImGui::TableNextColumn();
      ImGui::Text("%s (%d)", kLooks[i].label, int(kLooks[i].places.size()));
      for (int p = 0; p < kPlayers; ++p) {
        ImGui::TableNextColumn();
        bool on = (g_looks[p] >> i) & 1;
        if (ImGui::Checkbox(("##look" + std::to_string(p * 32 + i)).c_str(), &on)) Toggle(g_looks[p], i, on);
        pending(on, (l.looks[p] >> i) & 1);
      }
    }
    for (int i = 0; i < kBurstCount; ++i) {
      ImGui::TableNextRow();
      ImGui::TableNextColumn();
      ImGui::Text("%s (1)", kBursts[i].label);
      for (int p = 0; p < kPlayers; ++p) {
        ImGui::TableNextColumn();
        bool on = (g_bursts[p] >> i) & 1;
        if (ImGui::Checkbox(("##burst" + std::to_string(p * 32 + i)).c_str(), &on)) Toggle(g_bursts[p], i, on);
        if (match && ((l.bursts[p] >> i) & 1)) {
          ImGui::SameLine();
          if (ImGui::SmallButton(("Go##go" + std::to_string(p * 32 + i)).c_str())) shot(BurstEvent(p, i), 0);
        } else {
          pending(on, false);
        }
      }
    }
    ImGui::EndTable();
  }
  ImGui::TextDisabled("Shoe fire and trails are the game's own, any time. The rest are added as a match");
  ImGui::TextDisabled("loads (* = from the next match); unticking one hides it at once.");

  ImGui::SeparatorText("BOSS LIGHT SHOW");
  {
    const char* shows[kShowCount];
    for (int i = 0; i < kShowCount; ++i) shows[i] = kShows[i].label;
    int s = g_show;
    ImGui::SetNextItemWidth(w);
    if (ImGui::Combo("Court's lights (3)##show", &s, shows, kShowCount)) {
      const int was = g_show;
      g_show = s;
      if (!Fits(Wanted())) g_show = was;
    }
    ImGui::SameLine();
    bool on = g_show_on;
    if (ImGui::Checkbox("On##showon", &on)) g_show_on = on;
    pending(g_show > 0, l.show == g_show);
  }

  ImGui::SeparatorText("EFFECT SLOTS");
  {
    bool nr = g_no_reflections;
    if (ImGui::Checkbox("Free up slots: no trail reflections in the floor", &nr)) {
      g_no_reflections = nr;
      if (!nr && !Fits(Wanted())) {
        g_no_reflections = true;   // the choices need it: take some off first
      }
    }
    const Choice c = Wanted();
    int s, b;
    Measure(c, &s, &b);
    ImGui::TextDisabled("Effects added: %d of %d slots, %d%% of the text room.", s, SlotLimit(c),
                        100 * b / std::max(1, ByteLimit(c)));
  }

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
}
