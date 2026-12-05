// NBA JAM: On Fire Edition - demo mode: everything OpenJam TE adds, one after another, with a
// caption on screen for each, for a video.
//
// F8 (or the F10 panel's Fun page) starts it; F8 again stops it. It plays a script:
// demo_script.txt beside the game, written out with the built-in one the first time, so the
// order, timings and captions can be changed without a rebuild. A line is one command:
//
//   title Big text | small text     a card in the middle of the screen (until the next one)
//   caption Title | small text      a lower third (until the next caption, or `clear`)
//   clear                           no card, no caption
//   wait 4.5                        seconds before the next line
//   match                           wait until a match is being played (then a moment more)
//   set key=value key=value ...     the F10 panel's settings (live_tweaks.ini keys); "key=" removes
//   fire EVENT [index]              an effect event (the game's, e.g. GLASS_BREAK 1, or the panel's)
//   swap SLOT STEP                  the live player swap: slot 0-3 on court, step +1 / -1, 0 = back
//   music next | previous
//   panel camera|body|player|game|effects|fun|close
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
set fx.show=1 fx.show_on=0 fx.repeat=0
title OpenJam TE | Start a match: the demo begins when it does
match
# in the match: everything loaded off again until its turn
set fx.p1.looks=0 fx.p2.looks=0 fx.p3.looks=0 fx.p4.looks=0 fx.ball_extras=0
set fx.p1.bursts=0 fx.p2.bursts=0 fx.p3.bursts=0 fx.p4.bursts=0

title OpenJam TE | NBA JAM: On Fire Edition on PC, remodded
wait 5
clear

caption Cameras | 12 set views, first person, behind the player
set camera.mode=4 camera.view=2
wait 4
set camera.view=4
wait 4
set camera.view=6
wait 4
set camera.view=10
wait 4
set camera.mode=3
caption Behind the player | Follows your player round the court
wait 6
set camera.mode=2
caption First person | From the player's eyes
wait 6
set camera.mode=0
caption Dunk cam | Cuts in for the dunks
set camera.dunk_cam=1 camera.dunk_style=0
wait 5

caption Ball size | Small to huge, live
set game.ball_size=2.5
wait 5
set game.ball_size=0.6
wait 3
set game.ball_size=1.5
wait 3
set game.ball_size=1
caption Ball looks | The game's own fire, any time
set fx.ball=1
wait 4
set fx.ball=2
wait 3
set fx.ball=3
wait 3
set fx.ball=0

caption Big heads | Any size, for everyone
set heads.size_everyone=1 heads.size=2.2
wait 4
set heads.size=0.6
wait 3
caption Animated heads and ball | Pulsing, all together
set heads.size=1 animate.target=6 animate.style=0 animate.low=0.5 animate.high=3 animate.speed=1 animate.on=1
wait 7
set animate.on=0 heads.size_everyone=0

caption Body parts | Feet, hands, arms, the whole player
set body.big_feet=3
wait 4
set body.hands=2.5
wait 4
set body.upper_arms=1.8 body.forearms=1.8
wait 4
set body.big_feet=1 body.hands=1 body.upper_arms=1 body.forearms=1 body.whole_player=1.5
caption Giants | The whole player, live
wait 4
set body.whole_player=1

caption Players on fire | Flames, burning bodies, orbs, trails
set fx.p1.looks=1 fx.p2.looks=4 fx.p3.looks=2304 fx.p4.looks=72
set fx.p1.shoes=1 fx.p2.shoes=1 fx.p3.shoes=1 fx.p4.shoes=1
wait 6
set fx.p1.trail=1 fx.p2.trail=2 fx.p3.trail=1 fx.p4.trail=2
wait 5
set fx.p1.looks=0 fx.p2.looks=0 fx.p3.looks=0 fx.p4.looks=0
set fx.p1.shoes=0 fx.p2.shoes=0 fx.p3.shoes=0 fx.p4.shoes=0
set fx.p1.trail=0 fx.p2.trail=0 fx.p3.trail=0 fx.p4.trail=0

caption Effects on the ball | Shatter, fire ring, teleport
fire JBGL
wait 2
fire JBNV
wait 2
fire JBTP
wait 2
fire JBGL
wait 2
caption Ball on fire | And the effects going off every second
set fx.ball_extras=368 fx.repeat=2
wait 6
set fx.ball_extras=0 fx.repeat=0
caption Player bursts | Meteor, fire ring, shatter
fire J3XMT
wait 2
fire J2XNV
wait 2
fire J1XGF
wait 2
fire J4XGL
wait 2

caption The hoops | Burning nets, shattered glass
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

caption Boss light show | A boss court's lasers and lights, on any court
set fx.show_on=1
wait 7
set fx.show_on=0

caption Live player swap | Anyone in the game, mid-play: face, kit, number, ratings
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

caption Classic announcer | The 1993 arcade calls, switched live
set sound.announcer=1
wait 6
caption Music | Next track, any time
music next
wait 6

caption Rules, live | Unlimited turbo; on fire after one basket
set game.turbo_unlimited=15 game.rule.OnFire_BasketsToGoOnFire=1
wait 8
set game.turbo_unlimited=0 game.rule.OnFire_BasketsToGoOnFire=

caption The F10 panel | Everything here, by pad, mouse or keyboard
panel camera
wait 2.5
panel body
wait 2.5
panel player
wait 2.5
panel game
wait 2.5
panel effects
wait 2.5
panel fun
wait 2.5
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
  static const char* names[] = {"camera", "body", "player", "game", "effects", "fun"};
  for (int i = 0; i < 6; ++i)
    if (name == names[i]) return i;
  return -1;
}

void Start() {
  g_lines = Parse(LoadScript());
  g_at = 0;
  g_start = Now();
  g_wait_until = 0;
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
      NbaOverlayShow(l.rest == "close" ? -1 : PageOf(l.rest));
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

void Draw(ImGuiIO& io) {
  ImDrawList* dl = ImGui::GetForegroundDrawList();
  const float s = std::max(1.0f, io.DisplaySize.y / 720.0f);
  ImFont* big = NbaDisplayFont();
  ImFont* small = NbaTextFont();
  if (!big || !small) return;
  if (!g_title.empty()) {
    const float a = float(std::min(1.0, (Now() - g_title_at) / 0.4));
    const float bs = 64 * s, ss = 24 * s;
    const ImVec2 t = big->CalcTextSizeA(bs, FLT_MAX, 0, g_title.c_str());
    const ImVec2 u = small->CalcTextSizeA(ss, FLT_MAX, 0, g_title_sub.c_str());
    const float y = io.DisplaySize.y * 0.38f;
    dl->AddRectFilled(ImVec2(0, y - 24 * s), ImVec2(io.DisplaySize.x, y + t.y + u.y + 34 * s), Fade(kPlate, a));
    dl->AddLine(ImVec2(0, y - 24 * s), ImVec2(io.DisplaySize.x, y - 24 * s), Fade(kOrange, a), 3 * s);
    dl->AddLine(ImVec2(0, y + t.y + u.y + 34 * s), ImVec2(io.DisplaySize.x, y + t.y + u.y + 34 * s), Fade(kOrange, a), 3 * s);
    dl->AddText(big, bs, ImVec2((io.DisplaySize.x - t.x) / 2, y), Fade(kOrange, a), g_title.c_str());
    dl->AddText(small, ss, ImVec2((io.DisplaySize.x - u.x) / 2, y + t.y + 8 * s), Fade(kWhite, a), g_title_sub.c_str());
  }
  if (!g_caption.empty()) {
    const float a = float(std::min(1.0, (Now() - g_caption_at) / 0.3));
    const float slide = (1.0f - a) * 40 * s;
    const float bs = 38 * s, ss = 21 * s;
    const ImVec2 t = big->CalcTextSizeA(bs, FLT_MAX, 0, g_caption.c_str());
    const ImVec2 u = small->CalcTextSizeA(ss, FLT_MAX, 0, g_caption_sub.c_str());
    const float w = std::max(t.x, u.x) + 40 * s, h = t.y + u.y + 26 * s;
    const ImVec2 p(48 * s - slide, io.DisplaySize.y - h - 70 * s);
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), Fade(kPlate, a), 6 * s);
    dl->AddRectFilled(p, ImVec2(p.x + 6 * s, p.y + h), Fade(kOrange, a), 6 * s, ImDrawFlags_RoundCornersLeft);
    dl->AddText(big, bs, ImVec2(p.x + 22 * s, p.y + 8 * s), Fade(kOrange, a), g_caption.c_str());
    dl->AddText(small, ss, ImVec2(p.x + 22 * s, p.y + 12 * s + t.y), Fade(kWhite, a), g_caption_sub.c_str());
  }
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
