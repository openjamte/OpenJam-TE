// NBA JAM: On Fire Edition - a Match tab in the game's own Settings screen
//
// The F10 panel's match options as rows of the game's Options > Settings
// screen (and the one the pause menu opens), next to the Video tab: the
// screen is the game's, src/video_tab.cpp answers its questions for tab 9 as
// it does for Video (tab 8), and the answers come from here.
//
// Each row is a list of choices, and each choice is a set of the panel's own
// settings (the keys of live_tweaks.ini). Choosing one hands those values to
// the panel (src/settings.cpp), which puts them in the parts that own them on
// its next frame, exactly as if the file had said so, and saves the file - so
// the panel, the file and this tab always agree. The current choice is the one
// closest to the values as they are, so a value set to something else in the
// panel (a ball size of 0.88, say) shows as the nearest choice.

#include "match_settings.h"

#include <cmath>
#include <cstdlib>
#include <string>

#include "settings.h"

namespace {

using KeyValues = std::vector<std::pair<std::string, std::string>>;

struct Choice {
  std::string label;
  KeyValues set;   // "" as a value: the key removed (the game's own value)
};

struct Row {
  std::string name;
  std::vector<Choice> choices;
  int stock;   // what Restore Defaults picks
};

const std::vector<Row>& Rows() {
  static const std::vector<Row> rows = [] {
    std::vector<Row> r;
    {
      Row cam{"Camera", {{"Game's own", {{"camera.mode", "0"}}},
                         {"Free (move it with the sticks)", {{"camera.mode", "1"}}},
                         {"First person", {{"camera.mode", "2"}}},
                         {"Behind your player", {{"camera.mode", "3"}}}},
              0};
      const char* views[] = {"Rim, left end", "Rim, right end", "Top down, whole court", "Overhead on your player",
                             "High sideline", "High sideline, far side", "Isometric, near left",
                             "Isometric, near right", "Isometric, far left", "Isometric, far right",
                             "Baseline, left end", "Baseline, right end"};
      for (int i = 0; i < 12; ++i) cam.choices.push_back({views[i], {{"camera.mode", "4"}, {"camera.view", std::to_string(i)}}});
      r.push_back(cam);
    }
    r.push_back({"Dunk camera",
                 {{"Off", {{"camera.dunk_cam", "0"}}},
                  {"Circle round", {{"camera.dunk_cam", "1"}, {"camera.dunk_style", "0"}}},
                  {"Side, close", {{"camera.dunk_cam", "1"}, {"camera.dunk_style", "1"}}},
                  {"From behind", {{"camera.dunk_cam", "1"}, {"camera.dunk_style", "2"}}},
                  {"From the rim", {{"camera.dunk_cam", "1"}, {"camera.dunk_style", "3"}}}},
                 0});
    r.push_back({"Rim height (after a restart)",
                 {{"8 ft", {{"game.hoop_height_ft", "8"}}},
                  {"9 ft", {{"game.hoop_height_ft", "9"}}},
                  {"10 ft", {{"game.hoop_height_ft", "10"}}},
                  {"11 ft", {{"game.hoop_height_ft", "11"}}},
                  {"12 ft", {{"game.hoop_height_ft", "12"}}}},
                 2});
    r.push_back({"Ball size",
                 {{"Small", {{"game.ball_size", "0.75"}}},
                  {"Normal", {{"game.ball_size", "1"}}},
                  {"Big", {{"game.ball_size", "1.5"}}},
                  {"Huge", {{"game.ball_size", "2.5"}}}},
                 1});
    r.push_back({"Head size",
                 {{"Tiny", {{"heads.size_everyone", "1"}, {"heads.size", "0.6"}}},
                  {"Normal", {{"heads.size_everyone", "1"}, {"heads.size", "1"}}},
                  {"Big", {{"heads.size_everyone", "1"}, {"heads.size", "1.5"}}},
                  {"Huge", {{"heads.size_everyone", "1"}, {"heads.size", "2"}}}},
                 1});
    r.push_back({"Unlimited turbo", {{"Off", {{"game.turbo_unlimited", "0"}}}, {"Everyone", {{"game.turbo_unlimited", "15"}}}}, 0});
    r.push_back({"Comeback assist",
                 {{"Off", {{"game.rubber_banding", "0"}}},
                  {"Game's own", {{"game.rubber_banding", "1"}}},
                  {"Stronger", {{"game.rubber_banding", "2"}}}},
                 1});
    {
      Row fire{"Baskets in a row to catch fire", {{"Game's own", {{"game.rule.OnFire_BasketsToGoOnFire", ""}}}}, 0};
      for (int n = 1; n <= 6; ++n)
        fire.choices.push_back({std::to_string(n), {{"game.rule.OnFire_BasketsToGoOnFire", std::to_string(n)}}});
      r.push_back(fire);
    }
    r.push_back({"Vibration", {{"Off", {{"camera.vibration", "0"}}}, {"On", {{"camera.vibration", "1"}}}}, 1});
    return r;
  }();
  return rows;
}

// How far a choice is from the values as they are: 0 when it matches.
double Distance(const Choice& c, const std::map<std::string, std::string>& now) {
  double d = 0;
  for (const auto& [k, v] : c.set) {
    const auto it = now.find(k);
    if (v.empty() || it == now.end()) {
      d += (v.empty() == (it == now.end())) ? 0 : 1000;
      continue;
    }
    char* end1 = nullptr;
    char* end2 = nullptr;
    const double a = std::strtod(v.c_str(), &end1), b = std::strtod(it->second.c_str(), &end2);
    d += (*end1 == 0 && *end2 == 0) ? std::fabs(a - b) : (v == it->second ? 0 : 1000);
  }
  return d;
}

}  // namespace

std::vector<NbaMatchRow> NbaMatchRows() {
  const auto now = NbaSettingsSnapshot();
  std::vector<NbaMatchRow> out;
  for (const Row& r : Rows()) {
    NbaMatchRow m;
    m.name = r.name;
    double best = 1e18;
    for (size_t i = 0; i < r.choices.size(); ++i) {
      m.choices.push_back(r.choices[i].label);
      const double d = Distance(r.choices[i], now);
      if (d < best) {
        best = d;
        m.at = int(i);
      }
    }
    if (now.empty()) m.at = r.stock;   // nothing loaded yet
    out.push_back(m);
  }
  return out;
}

size_t NbaMatchRowCount() { return Rows().size(); }

void NbaMatchSet(int row, int at) {
  if (row < 0 || row >= int(Rows().size())) return;
  const Row& r = Rows()[size_t(row)];
  if (at < 0 || at >= int(r.choices.size())) return;
  NbaSettingsRequest(r.choices[size_t(at)].set);
}

void NbaMatchReset() {
  for (int i = 0; i < int(Rows().size()); ++i) NbaMatchSet(i, Rows()[size_t(i)].stock);
}
