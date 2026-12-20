// NBA JAM: On Fire Edition - demo mode: everything OpenJam TE adds, one after another, with a
// caption on screen for each, for a video.
//
// F8 (or the F10 panel's MORE page) starts it; F8 again stops it. It plays a script:
// demo_script.txt beside the game, written out with the built-in one the first time, so the
// order, timings and captions can be changed without a rebuild. A line is one command:
//
//   title Big text | small text     a big band along the bottom of the screen (until the next one)
//   caption Title | small text      a band along the bottom (until the next caption, or `clear`)
//   clear                           no card, no caption
//   wait 4.5                        seconds before the next line
//   match                           wait until a match is being played (then a moment more)
//   dunk 60                         wait until the game starts a dunk or alley-oop (at most 60 s)
//   set key=value key=value ...     the F10 panel's settings (live_tweaks.ini keys); "key=" removes
//   fire EVENT [index]              an effect event (the game's, e.g. GLASS_BREAK 1, or the panel's)
//   swap SLOT STEP                  the live player swap: slot 0-3 on court, step +1 / -1, 0 = back
//   music next | previous
//   panel camera|arena|body|player|game|effects|sound|more|close [0-1]   (how far down the page)
//   glide X Y Z YAW PITCH SECONDS   the free camera, flown there (degrees)
//   # anything                      a comment
//
// Settings go in exactly as the game's Settings screen puts them in (src/settings.cpp), and
// while the demo runs nothing is written to live_tweaks.ini; at the end, or when it is stopped,
// every setting it touched goes back to what it was and the swapped players come back. Each
// caption is logged with the time since the demo began ("demo: 12.3 s ..."), which is where
// to cut a recording of it into clips.

#include "demo_mode.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <rex/logging.h>

#include "camera.h"
#include "effects.h"
#include "host.h"
#include "live_pose.h"
#include "live_tweaks.h"
#include "mod_picker.h"
#include "music.h"
#include "player_swap.h"
#include "settings.h"

namespace {

const char* kDefaultScript = R"(# OpenJam TE demo - F8 starts and stops it. Edit freely: see src/demo_mode.cpp for the commands.
# Start it on the main menu (or anywhere before a match): the first lines switch on the effects
# that have to be in a match as it loads; then start a match (Play Now) and the demo runs.

set fx.no_reflections=1 fx.p1.looks=1 fx.p2.looks=4 fx.p3.looks=2304 fx.p4.looks=72
set fx.ball_extras=368 fx.p1.bursts=128 fx.p2.bursts=2 fx.p3.bursts=1 fx.p4.bursts=64
set fx.show=1 fx.show_on=0 fx.repeat=0 camera.dunk_cam=0 sound.announcer=1
title OpenJam TE | Start a match: the demo begins when it does
match
# in the match: everything loaded off again until its turn
set fx.p1.looks=0 fx.p2.looks=0 fx.p3.looks=0 fx.p4.looks=0 fx.ball_extras=0
set fx.p1.bursts=0 fx.p2.bursts=0 fx.p3.bursts=0 fx.p4.bursts=0
# the F10 panel on the right, clear of the captions at the bottom
set panel.x=660 panel.y=16 panel.w=600 panel.h=540 panel.text=1
# the computer plays everyone, so there is always something going on
set game.cpu_only=1

title OpenJam TE | NBA JAM: On Fire Edition on PC, remodded
wait 5

caption Camera | F10 > CAMERA: 12 set views, free camera, behind the player, first person
panel camera 0
wait 4
panel close
caption Behind the rim | F10 > CAMERA > Set views
set camera.mode=4 camera.view=0
wait 4
set camera.view=1
wait 4
caption Overhead and isometric | F10 > CAMERA > Set views
set camera.view=2
wait 3.5
set camera.view=6
wait 3.5
caption Baseline | F10 > CAMERA > Set views
set camera.view=10
wait 3.5
caption Free camera | F10 > CAMERA > Free camera: fly it with the sticks, or mouse and keys
glide 0 40 75 180 -30 2.5
wait 2.5
glide -46 14 32 125 -14 3.5
wait 3.5
glide -22 5 -30 60 -4 3.5
wait 3.5
glide 34 34 0 -90 -42 3.5
wait 4
caption Behind the player | F10 > CAMERA > Behind player
set camera.mode=3 camera.follow=-1
wait 7
caption First person | F10 > CAMERA > First person, from the player's eyes
set camera.mode=2 camera.first_person_eyes=1
wait 7
set camera.mode=0 camera.follow=-1

caption Ball size | F10 > GAME > Ball size
panel game 0
wait 3
panel close
set game.ball_size=2.5
wait 3
set game.ball_size=0.6
wait 3
set game.ball_size=1.8
wait 3
set game.ball_size=1
caption Ball looks | F10 > EFFECTS > The ball: the game's own fire, any time
panel effects 0
wait 3
panel close
set fx.ball=1
wait 3
set fx.ball=2
wait 3
set fx.ball=3
wait 3
set fx.ball=0

caption Head size | F10 > BODY > Head size: one player or everyone
panel body 1
wait 3
panel close
set heads.size_everyone=1 heads.size=2.4
wait 3
set heads.size=0.5
wait 3
set heads.size=1.6
wait 3
caption Animated heads | F10 > BODY > Head animation: pulse, wave, wobble, grow and pop
panel body 0.8
wait 3
panel close
set heads.size=1 animate.target=0 animate.style=1 animate.low=0.6 animate.high=2.6 animate.speed=0.8 animate.on=1
wait 6
set animate.style=2 animate.low=0.5 animate.high=3
wait 6
caption Heads and ball together | F10 > FUN > Animate
set animate.target=6 animate.style=0 animate.low=0.6 animate.high=2.8 animate.speed=0.7
wait 7
set animate.on=0 heads.size_everyone=0 heads.size=1

caption Body parts | F10 > BODY: feet, hands, arms, legs, neck, chest
panel body 0
wait 3
panel close
set body.big_feet=3
wait 3
set body.big_feet=1 body.hands=2.6
wait 3
set body.hands=1 body.upper_arms=1.9 body.forearms=1.9
wait 3
set body.upper_arms=1 body.forearms=1 body.thighs=1.7 body.shins=1.7
wait 3
set body.thighs=1 body.shins=1 body.neck=2.5 body.chest=1.5
wait 3
set body.neck=1 body.chest=1
caption Giants and minis | F10 > BODY > Whole player
set body.whole_player=1.5
wait 3
set body.whole_player=0.7
wait 3
set body.whole_player=1
caption Bodies, animated | F10 > FUN > Animate > Bodies
set animate.target=2 animate.style=0 animate.low=0.6 animate.high=1.7 animate.speed=0.6 animate.on=1
wait 6
set animate.on=0

caption Stats editor | F10 > PLAYER > Stats: each player's ten ratings and height, live
panel player 1
wait 7
panel close

caption Players on fire | F10 > EFFECTS > Each player: flames, burning bodies, orbs, trails
panel effects 0.3
wait 3
panel close
set fx.p1.looks=1 fx.p2.looks=4 fx.p3.looks=2304 fx.p4.looks=72
set fx.p1.shoes=1 fx.p2.shoes=1 fx.p3.shoes=1 fx.p4.shoes=1
wait 5
set fx.p1.trail=1 fx.p2.trail=2 fx.p3.trail=1 fx.p4.trail=2
wait 5
set fx.p1.looks=0 fx.p2.looks=0 fx.p3.looks=0 fx.p4.looks=0
set fx.p1.shoes=0 fx.p2.shoes=0 fx.p3.shoes=0 fx.p4.shoes=0
set fx.p1.trail=0 fx.p2.trail=0 fx.p3.trail=0 fx.p4.trail=0

caption Effects on the ball | F10 > EFFECTS > On the ball now: shatter, fire ring, teleport
panel effects 0.7
wait 3
panel close
fire JBGL
wait 2
fire JBNV
wait 2
fire JBTP
wait 2
caption Ball on fire | F10 > EFFECTS: ticked effects go off every second
set fx.ball_extras=368 fx.repeat=2
wait 6
set fx.ball_extras=0 fx.repeat=0
caption Player bursts | F10 > EFFECTS > Bursts: meteor, fire ring, shatter
fire J3XMT
wait 2
fire J2XNV
wait 2
fire J1XGF
wait 2
fire J4XGL
wait 2

caption The hoops | F10 > EFFECTS > The hoops: burning nets, shattered glass
fire NET_BURN 0
fire NET_BURN 1
wait 4
fire NET_BURN_BLUE 0
fire NET_BURN_BLUE 1
wait 3
fire GLASS_BREAK 0
wait 2
fire GLASS_BREAK 1
wait 3
fire NET_BURN_OFF 0
fire NET_BURN_OFF 1

caption Boss light show | F10 > EFFECTS > Light show: a boss court's lasers, on any court
set fx.show_on=1
wait 7
set fx.show_on=0

caption Live player swap | F10 > PLAYER > Swap players, or hold RB + d-pad
panel player 0
wait 3
panel close
swap 0 1
wait 3
swap 2 1
wait 3
swap 1 1
wait 3
swap 3 1
wait 3
swap 0 0
swap 1 0
swap 2 0
swap 3 0
wait 2

caption Classic announcer | F10 > SOUND > Announcer: the 1993 arcade calls, switched live
panel sound 0.5
wait 3
panel close
set sound.announcer=0
caption Rules, live | F10 > GAME: unlimited turbo, on fire after one basket
set game.turbo_unlimited=15 game.rule.OnFire_BasketsToGoOnFire=1
wait 14
caption Music | F10 > SOUND > Music: next track, any time
panel sound 0
music next
wait 3
panel close
wait 4
set game.turbo_unlimited=0 game.rule.OnFire_BasketsToGoOnFire=

caption The F10 panel | Everything here, by pad, mouse or keyboard
panel camera
wait 2
panel arena
wait 2
panel body
wait 2
panel player
wait 2
panel game
wait 2
panel effects
wait 2
panel sound
wait 2
panel more
wait 2
panel close

title OpenJam TE | github.com/openjamte/OpenJam-TE
wait 6
clear
)";

struct Line {
  std::string cmd;
  std::string rest;
};

std::atomic<bool> g_want_toggle{false};
bool g_running = false;
std::vector<Line> g_lines;
size_t g_at = 0;
double g_wait_until = 0;   // seconds since start
// `dunk`: waiting for the game to start a dunk (its count past this), until the time given
uint32_t g_dunk_past = 0;
std::atomic<bool> g_continue{false};   // "continue on": tap A now and then
double g_dunk_until = -1;
bool g_dunk_cam_wait = false;   // "dunkcam": the dunk cam switching on, not just a dunk
bool g_waiting_match = false;
double g_match_seen = -1;
double g_start = 0;
std::string g_title, g_title_sub, g_caption, g_caption_sub;
double g_title_at = 0, g_caption_at = 0;
std::map<std::string, std::string> g_before;   // the settings as they were
std::set<std::string> g_touched;
std::set<int> g_swapped;

double Now() { return double(NbaNowMs()) / 1000.0; }
double Since() { return Now() - g_start; }

std::filesystem::path ScriptFile() {
  // NBAJAM_DEMO_SCRIPT=<file>: another script (recording a showcase without touching yours)
  if (const std::string other = NbaEnv("NBAJAM_DEMO_SCRIPT"); !other.empty()) return std::filesystem::u8path(other);
  wchar_t exe[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  return std::filesystem::path(exe).parent_path() / "demo_script.txt";
}

std::string Trim(const std::string& s) {
  const size_t a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return "";
  return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

void Split(const std::string& s, std::string* a, std::string* b) {
  const size_t bar = s.find('|');
  *a = Trim(s.substr(0, bar));
  *b = bar == std::string::npos ? "" : Trim(s.substr(bar + 1));
}

std::vector<Line> Parse(const std::string& text) {
  std::vector<Line> out;
  std::istringstream in(text);
  std::string l;
  while (std::getline(in, l)) {
    l = Trim(l);
    if (l.empty() || l[0] == '#') continue;
    const size_t sp = l.find(' ');
    out.push_back({l.substr(0, sp), sp == std::string::npos ? "" : Trim(l.substr(sp + 1))});
  }
  return out;
}

std::string LoadScript() {
  const auto path = ScriptFile();
  std::ifstream in(path, std::ios::binary);
  if (in) {
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
  }
  std::ofstream out(path, std::ios::binary);
  if (out) out << kDefaultScript;
  REXLOG_INFO("demo: wrote {} (edit it to change the demo)", path.string());
  return kDefaultScript;
}

void Set(const std::string& rest) {
  std::vector<std::pair<std::string, std::string>> kv;
  std::istringstream in(rest);
  std::string item;
  while (in >> item) {
    const size_t eq = item.find('=');
    if (eq == std::string::npos) continue;
    const std::string k = item.substr(0, eq);
    kv.push_back({k, item.substr(eq + 1)});
    g_touched.insert(k);
  }
  NbaSettingsRequest(kv);
}

int PageOf(const std::string& name) {
  // the F10 panel's pages, in order (src/live_tweaks.cpp)
  static const char* names[] = {"camera", "arena", "body", "player", "game", "effects", "sound", "more"};
  for (int i = 0; i < 8; ++i)
    if (name == names[i]) return i;
  if (name == "fun") return 6;   // the old page: music and sound are on SOUND now
  return -1;
}

void Start() {
  g_lines = Parse(LoadScript());
  g_at = 0;
  g_start = Now();
  g_wait_until = 0;
  g_dunk_until = -1;
  g_waiting_match = false;
  g_match_seen = -1;
  g_title.clear();
  g_caption.clear();
  g_before = NbaSettingsSnapshot();
  g_touched.clear();
  g_swapped.clear();
  NbaSettingsHold(true);
  g_running = true;
  REXLOG_INFO("demo: started ({} lines)", g_lines.size());
}

void Stop() {
  std::vector<std::pair<std::string, std::string>> back;
  for (const std::string& k : g_touched) {
    const auto it = g_before.find(k);
    back.push_back({k, it == g_before.end() ? "" : it->second});
  }
  NbaSettingsRequest(back);
  for (int slot : g_swapped) NbaPlayerSwapAsk(slot, 0);
  NbaOverlayShow(-1);
  NbaSettingsHold(false);
  g_continue = false;
  g_running = false;
  g_title.clear();
  g_caption.clear();
  REXLOG_INFO("demo: stopped at {:.1f} s; {} setting(s) put back", Since(), back.size());
}

// Runs lines until one has to wait.
void Step() {
  const double t = Since();
  if (g_waiting_match) {
    if (!NbaCameraInMatch()) {
      g_match_seen = -1;
      return;
    }
    if (g_match_seen < 0) g_match_seen = t;
    if (t - g_match_seen < 3.0) return;
    g_waiting_match = false;
    g_start = Now();   // the timeline (and the log's times) count from the match
    REXLOG_INFO("demo: 0.0 s match started");
  }
  if (Since() < g_wait_until) return;
  if (g_dunk_until >= 0) {
    const uint32_t count = g_dunk_cam_wait ? NbaDunkCamCount() : NbaDunkCount();
    if (count == g_dunk_past && Since() < g_dunk_until) return;
    REXLOG_INFO("demo: {:.1f} s {}", Since(), count != g_dunk_past ? "a dunk" : "no dunk in time");
    g_dunk_until = -1;
  }
  while (g_at < g_lines.size()) {
    const Line& l = g_lines[g_at++];
    if (l.cmd == "wait") {
      g_wait_until = Since() + std::atof(l.rest.c_str());
      return;
    }
    if (l.cmd == "match") {
      g_waiting_match = true;
      return;
    }
    if (l.cmd == "continue") {   // continue on|off: tap A every 3 s (through the stats screens)
      g_continue = l.rest != "off";
      REXLOG_INFO("demo: {:.1f} s continue {}", Since(), g_continue ? "on" : "off");
      return;
    }
    if (l.cmd == "dunk" || l.cmd == "dunkcam") {   // dunk [most seconds]: until the game starts a
      // dunk or an alley-oop; dunkcam: until the dunk cam switches on for one
      const double most = l.rest.empty() ? 60.0 : std::atof(l.rest.c_str());
      g_dunk_cam_wait = l.cmd == "dunkcam";
      g_dunk_past = g_dunk_cam_wait ? NbaDunkCamCount() : NbaDunkCount();
      g_dunk_until = Since() + most;
      return;
    }
    if (l.cmd == "title") {
      Split(l.rest, &g_title, &g_title_sub);
      g_title_at = Now();
      g_caption.clear();
      REXLOG_INFO("demo: {:.1f} s title: {}", Since(), g_title);
    } else if (l.cmd == "caption") {
      Split(l.rest, &g_caption, &g_caption_sub);
      g_caption_at = Now();
      g_title.clear();
      REXLOG_INFO("demo: {:.1f} s caption: {} | {}", Since(), g_caption, g_caption_sub);
    } else if (l.cmd == "clear") {
      g_title.clear();
      g_caption.clear();
    } else if (l.cmd == "set") {
      Set(l.rest);
    } else if (l.cmd == "fire") {
      std::istringstream in(l.rest);
      std::string ev;
      int index = 0;
      in >> ev >> index;
      NbaFxShoot(ev, index);
    } else if (l.cmd == "swap") {
      int slot = 0, step = 1;
      std::istringstream in(l.rest);
      in >> slot >> step;
      NbaPlayerSwapAsk(slot, step);
      if (step) g_swapped.insert(slot); else g_swapped.erase(slot);
    } else if (l.cmd == "music") {
      if (l.rest == "previous") NbaMusicPrevious(); else NbaMusicNext();
    } else if (l.cmd == "panel") {
      std::istringstream in(l.rest);
      std::string page;
      float scroll = -1.0f;
      in >> page >> scroll;
      NbaOverlayShow(page == "close" ? -1 : PageOf(page), scroll);
    } else if (l.cmd == "glide") {
      float v[6] = {0, 26, 89, 180, -13, 2};
      std::istringstream in(l.rest);
      for (float& x : v) in >> x;
      for (const char* k : {"camera.mode", "camera.free_x", "camera.free_y", "camera.free_z", "camera.free_yaw",
                            "camera.free_pitch"})
        g_touched.insert(k);   // put back at the end like a setting
      NbaCameraGlide(v[0], v[1], v[2], v[3], v[4], v[5]);
    } else if (l.cmd == "end") {
      g_at = g_lines.size();
    } else {
      REXLOG_WARN("demo: don't know '{}'", l.cmd);
    }
  }
  Stop();   // the end of the script
}

// ---------------------------------------------------------------- the captions
const ImU32 kOrange = IM_COL32(255, 140, 26, 255);
const ImU32 kWhite = IM_COL32(240, 240, 240, 255);
const ImU32 kPlate = IM_COL32(12, 16, 24, 215);

ImU32 Fade(ImU32 c, float a) {
  const int alpha = int(((c >> IM_COL32_A_SHIFT) & 0xFF) * std::clamp(a, 0.0f, 1.0f));
  return (c & ~IM_COL32_A_MASK) | (ImU32(alpha) << IM_COL32_A_SHIFT);
}

// Both along the bottom of the screen, centred: the title (bigger) or the caption, with where
// the setting is underneath.
void Band(ImGuiIO& io, const std::string& top, const std::string& sub, double at, float top_px, float sub_px) {
  ImDrawList* dl = ImGui::GetForegroundDrawList();
  const float s = std::max(1.0f, io.DisplaySize.y / 720.0f);
  ImFont* big = NbaDisplayFont();
  ImFont* small = NbaTextFont();
  if (!big || !small) return;
  const float a = float(std::min(1.0, (Now() - at) / 0.3));
  const float bs = top_px * s, ss = sub_px * s;
  const ImVec2 t = big->CalcTextSizeA(bs, FLT_MAX, 0, top.c_str());
  const ImVec2 u = small->CalcTextSizeA(ss, FLT_MAX, 0, sub.c_str());
  const float h = t.y + (sub.empty() ? 0 : u.y + 6 * s) + 22 * s;
  const float y0 = io.DisplaySize.y - h - 10 * s + (1.0f - a) * 20 * s;
  dl->AddRectFilled(ImVec2(0, y0), ImVec2(io.DisplaySize.x, y0 + h), Fade(kPlate, a));
  dl->AddLine(ImVec2(0, y0), ImVec2(io.DisplaySize.x, y0), Fade(kOrange, a), 3 * s);
  dl->AddText(big, bs, ImVec2((io.DisplaySize.x - t.x) / 2, y0 + 10 * s), Fade(kOrange, a), top.c_str());
  if (!sub.empty())
    dl->AddText(small, ss, ImVec2((io.DisplaySize.x - u.x) / 2, y0 + 14 * s + t.y), Fade(kWhite, a), sub.c_str());
}

void Draw(ImGuiIO& io) {
  if (!g_title.empty()) Band(io, g_title, g_title_sub, g_title_at, 54, 24);
  else if (!g_caption.empty()) Band(io, g_caption, g_caption_sub, g_caption_at, 36, 21);
}

}  // namespace

void NbaDemoToggle() { g_want_toggle = true; }
bool NbaDemoRunning() { return g_running; }

void NbaDemoTick(ImGuiIO& io) {
  {   // NBAJAM_DEMO=1: start as the game starts (for recording it)
    static bool once = false;
    if (!once) {
      once = true;
      if (NbaEnvOn("NBAJAM_DEMO")) g_want_toggle = true;
    }
  }
  if (ImGui::IsKeyPressed(ImGuiKey_F8, false)) g_want_toggle = true;
  if (g_want_toggle.exchange(false)) {
    if (g_running) Stop(); else Start();
  }
  if (!g_running) return;
  Step();
  if (g_running) Draw(io);
}

int NbaDemoPadButtons() {
  if (!g_continue) return -1;
  return NbaNowMs() % 3000 < 150 ? 0x1000 : 0;   // A, held 150 ms every 3 s
}
