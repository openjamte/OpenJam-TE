// NBA JAM: On Fire Edition - swapping a player for another during play.
//
// The match loads each player's pictures (face, body skin, shoes, and the name on the HUD)
// once, as it starts, and draws them from where they were loaded for the rest of it; the
// player's record is not looked at again. So a swap is done by writing the other player's
// pictures over the ones in memory. The 360's graphics chip reads textures straight from
// memory in the form they have in the game files (XPR2 resources in ge_player_big.ast and
// ge_hud_big.ast), so a texture's file bytes are what is written; then the runtime's copy of
// guest memory has to be told (Memory::InvalidateHostWrite, SDK patch 0012), or it keeps
// drawing the old picture.
//
// What is where:
//  - player_swap_index.txt beside the game (nbajam-ofe-tools/editor/swap_index.py): every
//    player's team, name and texture names, per uniform.
//  - In memory a loaded texture's header is gone (zeroed); its pixels sit on 4 KB pages of
//    their own. player_swap_textures.txt (same tool) has each texture's pixel size and shape
//    and 32 bytes from the start and the middle of its pixels, so checking every page start
//    against those finds every player texture in the match - and from the faces, who is on court.
//  - In the files the pixels start at BE32(+0x04) + 12. Faces differ in file size by a few
//    bytes of header (the name's length), so only the pixel data is swapped, and only between
//    textures whose pixel data is the same size and shape.

#include "player_swap.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <imgui.h>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "guest_base.h"
#include "host.h"
#include "inflate.h"
#include "stat_store.h"
#include "body_scale.h"

namespace {

uint8_t* Base() { return reinterpret_cast<uint8_t*>(NbaGuestBase()); }
uint32_t BE32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
std::string Upper(std::string s) {
  for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
  return s;
}

std::vector<std::filesystem::path> Roots() {
  std::vector<std::filesystem::path> out;
  const std::string root = REXCVAR_GET(game_data_root);
  if (root.empty()) return out;
  std::filesystem::path r(root);
  out.push_back(r);
  if (r.parent_path().filename() == "mods") out.push_back(r.parent_path().parent_path());
  return out;
}

// ------------------------------------------------------------------ the game's archives
class Archive {
 public:
  bool Open(const std::filesystem::path& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::vector<uint8_t> head(0x30);
    f.read(reinterpret_cast<char*>(head.data()), 0x30);
    if (!f || std::memcmp(head.data(), "BGFA", 4) != 0) return false;
    auto le32 = [&](size_t o) { uint32_t v; std::memcpy(&v, head.data() + o, 4); return v; };
    const uint32_t files = le32(0x0C), info_off = le32(0x10);
    const uint8_t* sz = head.data() + 0x20;
    const int flag_kind = sz[1], extra = sz[2];
    const int ob = sz[3], zb = sz[4], sb = sz[5], shift = sz[6];
    const uint32_t ntags = le32(0x28), namesz = le32(0x2C);
    const int hb = (flag_kind == 0 ? 1 : 2) + extra;
    const size_t rec = size_t(hb + ob + zb + sb) + namesz;
    std::vector<uint8_t> table(rec * files);
    f.seekg(std::streamoff(info_off) + 4 * std::streamoff(ntags));
    f.read(reinterpret_cast<char*>(table.data()), std::streamsize(table.size()));
    if (!f) return false;
    auto field = [](const uint8_t* p, int n) { uint64_t v = 0; for (int i = 0; i < n; ++i) v |= uint64_t(p[i]) << (8 * i); return v; };
    for (uint32_t i = 0; i < files; ++i) {
      const uint8_t* r = table.data() + rec * i + hb;
      Entry e;
      e.offset = field(r, ob) << shift;
      e.zsize = uint32_t(field(r + ob, zb));
      const uint32_t grow = uint32_t(field(r + ob + zb, sb));
      e.usize = e.zsize + grow;
      e.packed = grow != 0;
      std::string name(reinterpret_cast<const char*>(r + ob + zb + sb), namesz);
      name.resize(std::strlen(name.c_str()));
      entries_[Upper(name)] = e;
    }
    path_ = path;
    return true;
  }
  bool Has(const std::string& name) const { return entries_.count(name) != 0; }
  std::vector<uint8_t> Read(const std::string& name) const {
    auto it = entries_.find(name);
    if (it == entries_.end()) return {};
    const Entry& e = it->second;
    std::ifstream f(path_, std::ios::binary);
    std::vector<uint8_t> z(e.zsize);
    f.seekg(std::streamoff(e.offset));
    f.read(reinterpret_cast<char*>(z.data()), std::streamsize(z.size()));
    if (!f) return {};
    if (!e.packed) return z;
    std::vector<uint8_t> out;
    out.reserve(e.usize);
    if (!NbaInflate(z.data(), z.size(), out)) return {};
    return out;
  }

 private:
  struct Entry {
    uint64_t offset = 0;
    uint32_t zsize = 0, usize = 0;
    bool packed = false;
  };
  std::filesystem::path path_;
  std::map<std::string, Entry> entries_;
};

// An XPR2 texture resource: where its pixels start, and their size and shape.
struct Xpr {
  uint32_t data = 0, length = 0, shape = 0;
  uint32_t mips = 0;   // where the smaller levels start, from the pixels (0 = none). In the file they
                       // follow the full-size image; in memory the game can put them elsewhere.
  bool ok = false;
};
// A body geometry (RSF _GEO): its vertex block, STRM count at +9, stride at +13, data at +21;
// shape = count << 8 | stride (as player_swap_textures.txt has it).
Xpr ParseGeo(const std::vector<uint8_t>& b) {
  Xpr x;
  for (size_t i = 0; i + 21 <= b.size(); ++i)
    if (std::memcmp(b.data() + i, "STRM", 4) == 0) {
      const uint32_t count = BE32(b.data() + i + 9), stride = BE32(b.data() + i + 13);
      if (uint64_t(i) + 21 + uint64_t(count) * stride > b.size()) return x;
      x.data = uint32_t(i + 21);
      x.length = count * stride;
      x.shape = count << 8 | stride;
      x.ok = true;
      return x;
    }
  return x;
}

Xpr Parse(const std::vector<uint8_t>& b) {
  Xpr x;
  if (b.size() < 0x40 || std::memcmp(b.data(), "XPR2", 4) != 0) return x;
  x.data = BE32(b.data() + 4) + 12;
  const uint32_t desc = BE32(b.data() + 0x14) + 40;
  if (x.data >= b.size() || desc + 12 > b.size()) return x;
  x.length = uint32_t(b.size()) - x.data;
  x.shape = BE32(b.data() + desc + 8);   // (width-1) | (height-1) << 13
  if (desc + 24 <= b.size()) {
    const uint32_t m = BE32(b.data() + desc + 20) & 0xFFFFF000u;   // fetch constant dword 5
    if (m > 0 && m < x.length) x.mips = m;
  }
  x.ok = true;
  return x;
}

// ------------------------------------------------------------------ who's who
enum Kind { kHead, kBody, kShoes, kName, kModel, kKinds };
const char* const kKindNames[kKinds] = {"face", "body", "shoes", "name", "build"};

struct Player {
  int id = 0, team = 0;
  std::string first, last, key, name_tex;
  std::vector<std::array<std::string, 3>> packs;   // head, body, shoes per uniform
  std::vector<int> ratings;                        // the ten, 1-10 (editor order)
  float height = 0;                                // ScaledHeight (0 = not in the index)
  std::vector<int> extras;      // speech id, hot spot, archetype, handedness (char), weight
  std::vector<std::string> moves;   // dunk, shot, loco package names
  std::string model;                 // body geometry (AVERAGE_BODY_GEO): its vertices are the build
  std::string Label() const { return first.empty() ? last : first + " " + last; }
};

bool EndsWith(const std::string& s, const char* suf) {
  const size_t L = std::strlen(suf);
  return s.size() > L && s.compare(s.size() - L, L, suf) == 0;
}

struct Print {
  std::string name;
  uint32_t length = 0, shape = 0;
  uint32_t at1 = 0, at2 = 0;   // where in the pixels the two samples are
  std::string s1, s2;          // 32 bytes each
  bool is_name = false;        // a HUD name texture
};
std::vector<Print> g_prints;

std::string Unhex(const std::string& h) {
  std::string out;
  for (size_t i = 0; i + 1 < h.size(); i += 2) out += char(std::stoi(h.substr(i, 2), nullptr, 16));
  return out;
}

void LoadPrints() {
  for (const auto& root : Roots()) {
    std::ifstream f(root / "player_swap_textures.txt");
    if (!f) continue;
    std::string line;
    while (std::getline(f, line)) {
      if (line.empty() || line[0] == '#') continue;
      std::vector<std::string> c;
      std::stringstream ss(line);
      std::string cell;
      while (std::getline(ss, cell, '	')) c.push_back(cell);
      if (c.size() < 7) continue;
      Print pr;
      pr.name = c[0];
      pr.length = uint32_t(std::stoul(c[1]));
      pr.shape = uint32_t(std::stoul(c[2]));
      pr.at1 = uint32_t(std::stoul(c[3]));
      pr.s1 = Unhex(c[4]);
      pr.at2 = uint32_t(std::stoul(c[5]));
      pr.s2 = Unhex(c[6]);
      pr.is_name = EndsWith(pr.name, "_NAME_TEX");
      if (pr.s1.size() == 32 && pr.s2.size() == 32 && pr.at1 + 32 <= pr.length && pr.at2 + 32 <= pr.length)
        g_prints.push_back(std::move(pr));
    }
    return;
  }
}

std::vector<Player> LoadIndex() {
  std::vector<Player> out;
  for (const auto& root : Roots()) {
    std::ifstream f(root / "player_swap_index.txt");
    if (!f) continue;
    std::string line;
    while (std::getline(f, line)) {
      if (line.empty() || line[0] == '#') continue;
      std::vector<std::string> c;
      std::stringstream ss(line);
      std::string cell;
      while (std::getline(ss, cell, '\t')) c.push_back(cell);
      if (c.size() < 7) continue;
      Player p;
      p.id = std::atoi(c[0].c_str());
      p.team = std::atoi(c[1].c_str());
      p.first = c[2];
      p.last = c[3];
      p.key = c[4];
      p.name_tex = c[5];
      std::stringstream ps(c[6]);
      std::string pack;
      while (std::getline(ps, pack, ';')) {
        std::array<std::string, 3> t;
        std::stringstream ts(pack);
        for (auto& s : t) std::getline(ts, s, ',');
        p.packs.push_back(t);
      }
      if (c.size() >= 9) p.height = std::strtof(c[8].c_str(), nullptr);
      if (c.size() >= 10) {
        std::stringstream es(c[9]);
        std::string v;
        while (std::getline(es, v, ',')) p.extras.push_back(std::atoi(v.c_str()));
      }
      if (c.size() >= 12) p.model = c[11];
      if (c.size() >= 11) {
        std::stringstream ms(c[10]);
        std::string v;
        while (std::getline(ms, v, ';')) p.moves.push_back(v);
      }
      if (c.size() >= 8) {
        std::stringstream rs(c[7]);
        std::string v;
        while (std::getline(rs, v, ',')) p.ratings.push_back(std::atoi(v.c_str()));
      }
      out.push_back(std::move(p));
    }
    REXLOG_INFO("player swap: {} players in {}", out.size(), (root / "player_swap_index.txt").string());
    return out;
  }
  return out;
}

// A texture as loaded in the match: its resource in guest memory, what it was, what it shows.
struct Loaded {
  uint32_t at = 0;       // guest address of the XPR2 resource
  std::string own;       // the texture it was loaded as
  std::string shows;     // the texture whose pixels are there now
  Xpr layout;            // the loaded one's (the memory's) layout
  bool loose = false;    // found by the slower search (kept for the match: the quick one misses it)
  uint32_t mips = 0;     // guest address of its smaller levels, once found (0 = not yet)
  bool no_mips = false;  // looked for and not found: only the full-size image is written
  std::string snap;      // 32 bytes from its middle as last seen / written: still there = still it
  void Snap() { snap.assign(reinterpret_cast<const char*>(Base() + at + layout.length / 2), 32); }
  bool Still() const {
    return snap.size() == 32 && std::memcmp(Base() + at + layout.length / 2, snap.data(), 32) == 0;
  }
};

// One player on court.
struct Slot {
  int original = -1, shown = -1;   // index players
  int pack = 0;                    // which uniform
  int tex[kKinds] = {-1, -1, -1, -1, -1};   // into g_loaded
  int stat_id = -1;                // the player's slot in the match's ratings (-1 = not found yet)
};

std::mutex g_lock;
std::vector<Player> g_index;
std::vector<Loaded> g_loaded;
std::vector<Slot> g_slots;
std::string g_status = "Start a match to swap players.";
std::deque<std::pair<int, int>> g_asks;   // (slot, step +1 / -1, 0 = back)
std::condition_variable g_wake;
int g_selected = 0;                 // the row the pad works on
std::string g_note;                 // shown on screen for a moment after a pad swap
uint64_t g_note_at = 0;
Archive g_players_ast, g_hud_ast;
bool g_ready = false;


// Every player texture in guest physical memory: (fingerprint index, page address).
std::vector<std::pair<int, uint32_t>> ScanPages() {
  std::vector<std::pair<int, uint32_t>> out;
  // by where the first sample is, then by its first 8 bytes
  std::map<uint32_t, std::unordered_multimap<uint64_t, int>> by_offset;
  for (size_t i = 0; i < g_prints.size(); ++i) {
    uint64_t k;
    std::memcpy(&k, g_prints[i].s1.data(), 8);
    by_offset[g_prints[i].at1].emplace(k, int(i));
  }
  uint8_t* base = Base();
  uint64_t a = 0xA0000000ull;
  while (a < 0xC0000000ull) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(base + a, &mbi, sizeof(mbi))) break;
    const uint64_t start = uint64_t(reinterpret_cast<uint8_t*>(mbi.BaseAddress) - base);
    const uint64_t end = start + mbi.RegionSize;
    const DWORD prot = mbi.Protect & 0xFF;
    if (mbi.State == MEM_COMMIT && !(mbi.Protect & PAGE_GUARD) && prot != PAGE_NOACCESS) {
      for (uint64_t p = ((start < a ? a : start) + 0xFFF) & ~0xFFFull; p < end; p += 0x1000)
        for (const auto& [off, prints] : by_offset) {
          if (p + off + 32 > end) continue;
          uint64_t k;
          std::memcpy(&k, base + p + off, 8);
          auto range = prints.equal_range(k);
          for (auto it = range.first; it != range.second; ++it) {
            const Print& pr = g_prints[size_t(it->second)];
            if (p + pr.length > end) continue;
            // a HUD name can differ in part from its file (the one under P1 does), so for names
            // either sample is enough - 32 varied bytes at the right place on a page
            const bool m1 = std::memcmp(base + p + pr.at1, pr.s1.data(), 32) == 0;
            if (!m1 && !pr.is_name) continue;
            const bool m2 = std::memcmp(base + p + pr.at2, pr.s2.data(), 32) == 0;
            if ((m1 && m2) || (pr.is_name && (m1 || m2))) {
              out.emplace_back(it->second, uint32_t(p));
              break;
            }
          }
        }
    }
    a = end > a ? end : a + 0x1000;
  }
  return out;
}

const Archive& ArchiveFor(Kind k) { return k == kName ? g_hud_ast : g_players_ast; }

// A texture whose pixels in memory differ in places from its file (the HUD's name under P1 is
// one): the page where most of 16 samples spread through it match, or 0.
uint32_t FindLoose(const std::vector<uint8_t>& px) {
  if (px.size() < 0x2000) return 0;
  std::vector<size_t> at;
  for (int i = 1; i <= 16; ++i) {
    size_t o = (px.size() * size_t(i) / 17) & ~size_t(31);
    // a stretch with some variety in it (blank ones match empty memory)
    while (o + 32 < px.size()) {
      int distinct = 0;
      bool seen[256] = {};
      for (size_t k = 0; k < 32; ++k) if (!seen[px[o + k]]) { seen[px[o + k]] = true; ++distinct; }
      if (distinct >= 8) break;
      o += 32;
    }
    if (o + 32 < px.size()) at.push_back(o);
  }
  if (at.size() < 10) return 0;
  uint8_t* base = Base();
  uint32_t best = 0;
  size_t best_n = 0;
  uint64_t a = 0xA0000000ull;
  while (a < 0xC0000000ull) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(base + a, &mbi, sizeof(mbi))) break;
    const uint64_t start = uint64_t(reinterpret_cast<uint8_t*>(mbi.BaseAddress) - base);
    const uint64_t end = start + mbi.RegionSize;
    const DWORD prot = mbi.Protect & 0xFF;
    if (mbi.State == MEM_COMMIT && !(mbi.Protect & PAGE_GUARD) && prot != PAGE_NOACCESS) {
      for (uint64_t p = ((start < a ? a : start) + 0xFFF) & ~0xFFFull; p + px.size() <= end; p += 0x1000) {
        size_t n = 0;
        for (size_t i = 0; i < at.size(); ++i) {
          if (std::memcmp(base + p + at[i], px.data() + at[i], 32) == 0) ++n;
          if (n + (at.size() - i - 1) <= best_n) break;   // can't beat the best
        }
        if (n > best_n) { best_n = n; best = uint32_t(p); }
      }
    }
    a = end > a ? end : a + 0x1000;
  }
  return best_n >= 10 ? best : 0;
}

std::string TexOf(const Player& p, int pack, Kind k) {
  if (k == kName) return p.name_tex;
  if (k == kModel) return p.model;
  if (p.packs.empty()) return "";
  return p.packs[size_t(std::min<int>(pack, int(p.packs.size()) - 1))][size_t(k)];
}

// Find the players on court from the faces in memory. g_lock held.
void Survey() {
  const uint64_t t0 = NbaNowMs();
  const auto pages = ScanPages();
  // keep what we already know about textures still there (so a swap isn't forgotten: a page
  // we wrote another player's pixels to no longer looks like its own texture)
  std::vector<Loaded> loaded;
  for (const Loaded& old : g_loaded)
    if ((old.shows != old.own || old.loose) && old.Still()) loaded.push_back(old);
  for (const auto& [pi, at] : pages) {
    const Print& pr = g_prints[size_t(pi)];
    bool known = false;
    for (const Loaded& l : loaded) known = known || l.at == at;
    if (known) continue;
    Loaded l;
    l.at = at;
    l.own = pr.name;
    l.shows = pr.name;
    l.layout.ok = true;
    l.layout.data = 0;
    l.layout.length = pr.length;
    l.layout.shape = pr.shape;
    loaded.push_back(l);
  }
  // Some players' textures are the same pixels under another name (a stock body, team shoes),
  // and the scan names those after whichever comes first - so a texture counts as found when
  // something with the same pixels is loaded.
  auto same_pixels = [](const std::string& x, const std::string& y) {
    if (x == y) return true;
    const Print *a = nullptr, *b = nullptr;
    for (const Print& pr : g_prints) {
      if (pr.name == x) a = &pr;
      if (pr.name == y) b = &pr;
    }
    return a && b && a->length == b->length && a->at1 == b->at1 && a->at2 == b->at2 && a->s1 == b->s1 &&
           a->s2 == b->s2;
  };
  auto find = [&](const std::string& n) {
    if (n.empty()) return -1;
    for (size_t i = 0; i < loaded.size(); ++i)
      if (loaded[i].own == n) return int(i);
    for (size_t i = 0; i < loaded.size(); ++i)
      if (same_pixels(loaded[i].own, n)) return int(i);
    return -1;
  };
  std::vector<Slot> slots;
  std::set<int> taken;
  for (size_t li = 0; li < loaded.size(); ++li) {
    const std::string& n = loaded[li].own;
    if (!EndsWith(n, "_HEAD_DIF")) continue;
    // whose face is it (a real roster player rather than a hidden copy, when there's a choice)
    int who = -1, pack = 0;
    for (size_t i = 0; i < g_index.size(); ++i)
      for (size_t k = 0; k < g_index[i].packs.size(); ++k)
        if (g_index[i].packs[k][0] == n && (who < 0 || (g_index[size_t(who)].team == 99 && g_index[i].team != 99))) {
          who = int(i);
          pack = int(k);
        }
    if (who < 0 || taken.count(who)) continue;
    taken.insert(who);
    Slot s;
    s.original = who;
    s.pack = pack;
    for (const Slot& old : g_slots)
      if (old.original == who) { s.shown = old.shown; s.stat_id = old.stat_id; }
    if (s.shown < 0) s.shown = who;
    for (int k = 0; k < kKinds; ++k) s.tex[k] = find(TexOf(g_index[size_t(who)], pack, Kind(k)));
    slots.push_back(s);
  }
  // names the samples missed (P1's): look for them by more of their pixels
  for (Slot& sl : slots) {
    if (sl.tex[kName] >= 0) continue;
    const std::string want = g_index[size_t(sl.original)].name_tex;
    if (want.empty()) continue;
    static std::map<std::string, uint64_t> tried;   // the slow search at most once a minute per name
    if (tried.count(want) && NbaNowMs() - tried[want] < 60000) continue;
    tried[want] = NbaNowMs();
    const std::vector<uint8_t> file = g_hud_ast.Read(want);
    const Xpr x = Parse(file);
    if (!x.ok) continue;
    const std::vector<uint8_t> px(file.begin() + x.data, file.end());
    const uint32_t at = FindLoose(px);
    if (!at) continue;
    Loaded l;
    l.at = at;
    l.own = want;
    l.shows = want;
    l.layout.ok = true;
    l.layout.data = 0;
    l.layout.length = x.length;
    l.layout.shape = x.shape;
    l.loose = true;
    l.Snap();
    loaded.push_back(l);
    sl.tex[kName] = int(loaded.size()) - 1;
    REXLOG_INFO("player swap: {} found by its pixels at 0x{:08X}", want, at);
  }
  // a steady order for the panel: by team, then as listed
  std::sort(slots.begin(), slots.end(), [](const Slot& x, const Slot& y) {
    const Player& a = g_index[size_t(x.original)];
    const Player& b = g_index[size_t(y.original)];
    return a.team != b.team ? a.team < b.team : x.original < y.original;
  });
  bool changed = slots.size() != g_slots.size();
  for (size_t i = 0; !changed && i < slots.size(); ++i) changed = slots[i].original != g_slots[i].original;
  if (changed) {
    std::string found;
    for (const Loaded& l : loaded) found += " " + l.own;
    REXLOG_INFO("player swap: found{}", found);
    for (const Slot& sl : slots)
      REXLOG_INFO("player swap:   {} - face {} body {} shoes {} name {}", g_index[size_t(sl.original)].Label(),
                  sl.tex[0] >= 0, sl.tex[1] >= 0, sl.tex[2] >= 0, sl.tex[3] >= 0);
  }
  g_loaded = std::move(loaded);
  g_slots = std::move(slots);
  g_status = g_slots.empty() ? "No players found on court yet." : "";
  if (changed)
    REXLOG_INFO("player swap: {} textures in memory, {} players on court ({} ms)", g_loaded.size(), g_slots.size(),
                NbaNowMs() - t0);
}

// Where a loaded texture's smaller levels are. The game often loads them apart from the
// full-size image (for the players of a match: next to it, or megabytes away), so they're found
// by their bytes: those of the picture showing now. Right after the image is tried first.
uint32_t FindMips(const Loaded& l, const std::vector<uint8_t>& showing, const Xpr& sx) {
  if (!sx.ok || !sx.mips || sx.length != l.layout.length) return 0;
  const uint8_t* want = showing.data() + sx.data + sx.mips;
  const uint32_t len = sx.length - sx.mips;
  uint8_t* base = Base();
  auto here = [&](uint64_t a) { return std::memcmp(base + a, want, len) == 0; };
  const uint64_t next = uint64_t(l.at) + l.layout.data + sx.mips;
  MEMORY_BASIC_INFORMATION mbi{};
  if (VirtualQuery(base + next, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT &&
      reinterpret_cast<uint8_t*>(mbi.BaseAddress) + mbi.RegionSize >= base + next + len && here(next))
    return uint32_t(next);
  std::vector<uint64_t> found;
  const uint64_t lo = l.at & 0xE0000000u, hi = lo + 0x20000000ull;   // the same view of memory
  for (uint64_t a = lo; a < hi;) {
    if (!VirtualQuery(base + a, &mbi, sizeof(mbi))) break;
    const uint64_t start = uint64_t(reinterpret_cast<uint8_t*>(mbi.BaseAddress) - base);
    const uint64_t end = std::min<uint64_t>(start + mbi.RegionSize, hi);
    if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
      for (uint64_t x = (std::max(start, a) + 0xFFF) & ~0xFFFull; x + len <= end; x += 0x1000)
        if (std::memcmp(base + x, want, 16) == 0 && here(x)) found.push_back(x);
    if (end <= a) break;
    a = end;
  }
  if (found.empty()) return 0;
  // copies with the same pixels (another texture identical to it): the nearest
  uint64_t best = found[0];
  auto dist = [&](uint64_t a) { return a > l.at ? a - l.at : l.at - a; };
  for (uint64_t a : found)
    if (dist(a) < dist(best)) best = a;
  if (found.size() > 1)
    REXLOG_INFO("player swap: {} smaller levels found {} times, the nearest used", l.own, found.size());
  return uint32_t(best);
}

// Put player `to`'s pictures on slot `s`. g_lock held. Returns what changed, for the log.
std::string Apply(Slot& s, int to) {
  const Player& p = g_index[size_t(to)];
  std::string done;
  auto* kernel = rex::system::kernel_state();
  // The build (body vertices: the other build's vertex block, byte for byte); NBAJAM_SWAP_BUILD=0
  // turns it off. (It was off, blamed for players losing their legs - that was the face write
  // running past the face, fixed in FindMips. A player drawn plain white now and then is the
  // emulator's, not this: it happens with no swap at all.)
  static const bool builds = NbaEnv("NBAJAM_SWAP_BUILD") != "0";
  static const std::string skip_kinds = NbaEnv("NBAJAM_SWAP_SKIP");   // tests: face, body, shoes, name
  for (int k = 0; k < kKinds; ++k) {
    if (s.tex[k] < 0) continue;
    if (k == kModel && !builds) continue;
    if (skip_kinds.find(kKindNames[k]) != std::string::npos) continue;
    Loaded& l = g_loaded[size_t(s.tex[k])];
    if (!l.layout.ok) continue;
    // shoes and builds another player on court has too are left alone (one copy is loaded per
    // match and drawn for everyone using it, so they'd change on both)
    if (k == kShoes || k == kModel) {
      bool shared = false;
      for (const Slot& o : g_slots)
        if (&o != &s && o.tex[k] == s.tex[k]) shared = true;
      if (shared) continue;
    }
    const std::string want = TexOf(p, s.pack, Kind(k));
    if (want.empty() || want == l.shows) continue;
    const std::vector<uint8_t> file = ArchiveFor(Kind(k)).Read(want);
    const Xpr x = k == kModel ? ParseGeo(file) : Parse(file);
    if (!x.ok || x.length != l.layout.length || x.shape != l.layout.shape) {
      REXLOG_INFO("player swap: {} {} doesn't fit {} - left as it was", kKindNames[k], want, l.own);
      continue;
    }
    // The full-size image is where the texture was found; the smaller levels are written only
    // where they really are (writing the file's whole length from the image ran over whatever
    // the game had put after it - other players' legs, for one).
    const uint32_t at = l.at + l.layout.data;
    const uint32_t image = (k == kModel || !x.mips) ? x.length : x.mips;
    if (x.mips && !l.mips && !l.no_mips) {
      const std::vector<uint8_t> showing = l.shows == want ? file : ArchiveFor(Kind(k)).Read(l.shows);
      l.mips = FindMips(l, showing, Parse(showing));
      l.no_mips = !l.mips;
      if (!l.mips) REXLOG_INFO("player swap: {}'s smaller levels not found - only its full-size image changes", l.own);
    }
    std::memcpy(Base() + at, file.data() + x.data, image);
    if (kernel && kernel->memory()) kernel->memory()->InvalidateHostWrite(at, image);
    if (x.mips && l.mips) {
      std::memcpy(Base() + l.mips, file.data() + x.data + x.mips, x.length - x.mips);
      if (kernel && kernel->memory()) kernel->memory()->InvalidateHostWrite(l.mips, x.length - x.mips);
    }
    if (NbaEnvOn("NBAJAM_SWAP_LOG"))
      REXLOG_INFO("player swap: wrote {} {} over {}: image 0x{:08X}..0x{:08X}, smaller levels at 0x{:08X}",
                  kKindNames[k], want, l.own, at, at + image, l.mips);
    l.shows = want;
    l.Snap();
    done += std::string(done.empty() ? "" : ", ") + kKindNames[k];
  }
  // the ratings: the match keeps them as rating / 10 per match slot; find this player's slot
  // by his original ratings, then put the new player's there
  const Player& orig = g_index[size_t(s.original)];
  if (orig.ratings.size() == 10 && p.ratings.size() == 10) {
    if (s.stat_id < 0) {
      float want[10];
      for (int k = 0; k < 10; ++k) want[k] = float(orig.ratings[size_t(k)]) / 10.0f;
      s.stat_id = NbaStatFindPlayer(want);
    }
    float set[10];
    for (int k = 0; k < 10; ++k) set[k] = float(p.ratings[size_t(k)]) / 10.0f;
    if (s.stat_id >= 0 && NbaStatSetRatings(s.stat_id, set)) {
      done += std::string(done.empty() ? "" : ", ") + "ratings";
      if (p.height > 0 && NbaStatSetHeight(s.stat_id, p.height)) done += ", height";
      // the build, as arm bulk (the body itself isn't swapped - see kModel): thin and ripped
      // measured against average in bone space (nbajam-ofe-tools RUNTIME_FINDINGS)
      // NBAJAM_SWAP_ARMS=0 turns it off. (It was off for a while, blamed for players losing
      // their legs - that was the face write running past the face, fixed in FindMips.)
      static const bool arms = NbaEnv("NBAJAM_SWAP_ARMS") != "0";
      if (!builds && arms) {
        auto bulk = [](const std::string& geo, float out[4]) {
          out[0] = out[1] = out[2] = out[3] = 1;
          if (geo == "THIN_BODY_GEO") { out[0] = 0.83f; out[1] = 0.91f; out[2] = 0.80f; out[3] = 0.94f; }
          if (geo == "RIPPED_BODY_GEO") { out[0] = 1.07f; out[1] = 1.05f; out[2] = 1.06f; out[3] = 1.12f; }
        };
        float from[4], want[4];
        bulk(orig.model, from);
        bulk(p.model, want);
        NbaBodySetBuild(s.stat_id, want[0] / from[0], want[1] / from[1], want[2] / from[2], want[3] / from[3]);
        if (orig.model != p.model && !orig.model.empty() && !p.model.empty()) done += ", build (arms)";
      }
      // NBAJAM_SWAP_SKIP (tests): any of dunk, shot, loco, extras - left out of a swap
      static const std::string skip = NbaEnv("NBAJAM_SWAP_SKIP");
      static const char* const kExtraKeys[] = {"PLAYER_SPEECH_ID", "PLAYER_HOTSPOT_ID", "PLAYER_ARCHETYPE",
                                               "PLAYER_HANDEDNESS", "PLAYER_WEIGHT"};
      int extras = 0;
      for (size_t k = 0; k < p.extras.size() && k < 5 && skip.find("extras") == std::string::npos; ++k)
        extras += NbaStatSetInt(kExtraKeys[k], s.stat_id, uint32_t(p.extras[k])) ? 1 : 0;
      if (extras) done += ", announcer and hot spot";
      static const char* const kMoveKeys[] = {"PLAYER_PACKAGE_DUNK", "PLAYER_PACKAGE_SHOT", "PLAYER_PACKAGE_LOCO"};
      static const char* const kMoveNames[] = {"dunk", "shot", "loco"};
      // NBAJAM_SWAP_MOVES=0 turns them off. (Also blamed for missing legs before the face
      // write was fixed; with it fixed, swaps with new moves test clean.)
      static const bool moves = NbaEnv("NBAJAM_SWAP_MOVES") != "0";
      for (size_t k = 0; moves && k < p.moves.size() && k < 3; ++k)
        if (!p.moves[k].empty() && skip.find(kMoveNames[k]) == std::string::npos) {
          // only packages another player on court has (loaded); setting one that isn't loaded
          // (through the game's setter, NbaStatSetText) broke every player's animation
          if (NbaStatSetTextIfLoaded(kMoveKeys[k], s.stat_id, p.moves[k]))
            done += std::string(", ") + kMoveNames[k];
        }
      float now[10];
      if (NbaStatRatings(s.stat_id, now))
        REXLOG_INFO("player swap: match slot {} ratings now {:.1f} {:.1f} {:.1f} {:.1f} {:.1f} {:.1f} {:.1f} {:.1f} {:.1f} {:.1f}",
                    s.stat_id, now[0] * 10, now[1] * 10, now[2] * 10, now[3] * 10, now[4] * 10, now[5] * 10, now[6] * 10,
                    now[7] * 10, now[8] * 10, now[9] * 10);
    }
    else
      REXLOG_INFO("player swap: {}'s ratings not found in the match", orig.Label());
  }
  s.shown = to;
  return done;
}

// The next player for a slot: the same team's roster in order, skipping players on court.
int Next(const Slot& s, int step) {
  const int team = g_index[size_t(s.original)].team;
  std::vector<int> roster;
  for (size_t i = 0; i < g_index.size(); ++i)
    if (g_index[i].team == team) roster.push_back(int(i));
  if (roster.size() < 2) return s.shown;
  auto at = std::find(roster.begin(), roster.end(), s.shown);
  int i = at == roster.end() ? 0 : int(at - roster.begin());
  for (size_t tries = 0; tries < roster.size(); ++tries) {
    i = (i + step + int(roster.size())) % int(roster.size());
    const int cand = roster[size_t(i)];
    // only players whose face fits where this one's is (a half swap looks wrong)
    if (s.tex[kHead] >= 0 && cand != s.original) {
      const Loaded& head = g_loaded[size_t(s.tex[kHead])];
      const std::string want = TexOf(g_index[size_t(cand)], s.pack, kHead);
      bool fits = false;
      for (const Print& pr : g_prints)
        if (pr.name == want) fits = pr.length == head.layout.length && pr.shape == head.layout.shape;
      if (!fits) continue;
    }
    bool busy = false;
    for (const Slot& o : g_slots)
      if (&o != &s && o.shown == cand) busy = true;
    if (!busy) return cand;
  }
  return s.shown;
}

void Worker() {
  {
    std::lock_guard<std::mutex> g(g_lock);
    g_index = LoadIndex();
    LoadPrints();
    // the archives: the mod's own if it has them, else the base game's
    for (const auto& root : Roots())
      if (g_players_ast.Open(root / "data/xenon/bigs/ge_player_big.ast")) break;
    for (const auto& root : Roots())
      if (g_hud_ast.Open(root / "data/xenon/bigs/ge_hud_big.ast")) break;
    g_ready = !g_index.empty() && !g_prints.empty();
    if (!g_ready) g_status = "No player_swap_index.txt / player_swap_textures.txt beside the game (editor: swap_index.py).";
  }
  uint64_t surveyed = 0;
  for (;;) {
    std::unique_lock<std::mutex> g(g_lock);
    g_wake.wait_for(g, std::chrono::seconds(3));
    if (!g_ready) continue;
    const uint64_t now = NbaNowMs();
    // look again now and then (a new match loads new textures) and before every swap
    if (now - surveyed > 6000 || !g_asks.empty()) {
      Survey();
      surveyed = now;
    }
    while (!g_asks.empty()) {
      const auto [si, step] = g_asks.front();
      g_asks.pop_front();
      if (si < 0 || si >= int(g_slots.size())) continue;
      Slot& s = g_slots[size_t(si)];
      const int to = step == 0 ? s.original : Next(s, step);
      if (to == s.shown) continue;
      const uint64_t t0 = NbaNowMs();
      const std::string what = Apply(s, to);
      g_note = to == s.original ? g_index[size_t(to)].Label() + " is back"
                                : g_index[size_t(to)].Label() + " in for " + g_index[size_t(s.original)].Label();
      if (what.empty()) g_note += " (nothing fitted)";
      g_note_at = NbaNowMs();
      REXLOG_INFO("player swap: {} -> {} ({}; {} ms)", g_index[size_t(s.original)].Label(),
                  g_index[size_t(to)].Label(), what.empty() ? "nothing fitted" : what, NbaNowMs() - t0);
    }
  }
}

std::atomic<bool> g_started{false};

void Start() {
  if (g_started.exchange(true)) return;
  std::thread(Worker).detach();
  // NBAJAM_STAT_PROBE=ms (research): log some store keys for the four slots at that time
  const std::string probe = NbaEnv("NBAJAM_STAT_PROBE");
  if (!probe.empty())
    std::thread([probe] {
      const uint64_t t0 = NbaNowMs();
      while (NbaNowMs() - t0 < std::strtoull(probe.c_str(), nullptr, 10))
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
      for (const char* key : {"PLAYER_PACKAGE_DUNK", "PLAYER_PACKAGE_SHOT", "PLAYER_PACKAGE_LOCO", "PLAYER_SPEECH_ID",
                              "PLAYER_HOTSPOT_ID", "PLAYER_HANDEDNESS", "PLAYER_ARCHETYPE", "PLAYER_WEIGHT",
                              "PLAYER_JERSEY", "PLAYER_ASSET_ID", "PLAYER_POSITION", "PLAYER_COLOUR", "PLAYER_BODY",
                              "PLAYER_HEAD", "PLAYER_SHOES", "PLAYER_HEIGHT", "PLAYER_INDEX", "PLAYER_TEAM_INDEX"}) {
        std::string vals;
        for (int id = 0; id < 4; ++id) {
          uint32_t v = 0;
          char b[16];
          std::snprintf(b, sizeof(b), " %08X", NbaStatGetInt(key, id, &v) ? v : 0xDEADu);
          vals += b;
        }
        REXLOG_INFO("stat probe: {}:{}", key, vals);
      }
    }).detach();
  // NBAJAM_SWAP_TEST="ms:slot:step,..." (tests): ask for swaps at those times
  const std::string plan = NbaEnv("NBAJAM_SWAP_TEST");
  if (!plan.empty())
    std::thread([plan] {
      const uint64_t t0 = NbaNowMs();
      std::stringstream ss(plan);
      std::string step;
      while (std::getline(ss, step, ',')) {
        unsigned long long ms = 0;
        int slot = 0, dir = 1;
        if (std::sscanf(step.c_str(), "%llu:%d:%d", &ms, &slot, &dir) < 2) continue;
        while (NbaNowMs() - t0 < ms) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        NbaPlayerSwapAsk(slot, dir);
      }
    }).detach();
}

}  // namespace

void NbaPlayerSwapStart() { Start(); }

void NbaPlayerSwapAsk(int slot, int step) {
  Start();
  {
    std::lock_guard<std::mutex> g(g_lock);
    g_asks.emplace_back(slot, step);
  }
  g_wake.notify_one();
}

void NbaPlayerSwapPad(int what) {
  Start();
  {
    std::lock_guard<std::mutex> g(g_lock);
    if (g_slots.empty()) {
      g_note = "No players to swap yet";
      g_note_at = NbaNowMs();
      return;
    }
    if (what == 0) {   // the next player on court
      g_selected = (g_selected + 1) % int(g_slots.size());
      g_note = "Swapping: " + g_index[size_t(g_slots[size_t(g_selected)].shown)].Label();
      g_note_at = NbaNowMs();
      return;
    }
    g_selected = std::min(g_selected, int(g_slots.size()) - 1);
    g_asks.emplace_back(g_selected, what);
  }
  g_wake.notify_one();
}

void NbaPlayerSwapNote() {
  std::lock_guard<std::mutex> g(g_lock);
  if (g_note.empty() || NbaNowMs() - g_note_at > 2500) return;
  const ImVec2 ds = ImGui::GetIO().DisplaySize;
  ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.80f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
  ImGui::SetNextWindowBgAlpha(0.6f);
  ImGui::Begin("##swapnote", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
               ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
  ImGui::SetWindowFontScale(std::max(1.0f, ds.y / 480.0f));
  ImGui::TextUnformatted(g_note.c_str());
  ImGui::End();
}

void NbaPlayerSwapUi() {
  Start();
  std::lock_guard<std::mutex> g(g_lock);
  if (!g_status.empty()) ImGui::TextDisabled("%s", g_status.c_str());
  for (size_t i = 0; i < g_slots.size(); ++i) {
    const Slot& s = g_slots[i];
    ImGui::PushID(int(i));
    if (ImGui::ArrowButton("##prev", ImGuiDir_Left)) { g_asks.emplace_back(int(i), -1); g_wake.notify_one(); }
    ImGui::SameLine();
    if (ImGui::ArrowButton("##next", ImGuiDir_Right)) { g_asks.emplace_back(int(i), 1); g_wake.notify_one(); }
    ImGui::SameLine();
    const Player& shown = g_index[size_t(s.shown)];
    if (int(i) == g_selected) { ImGui::SameLine(0, 0); ImGui::TextUnformatted(">"); ImGui::SameLine(); }
    if (s.shown == s.original)
      ImGui::Text("%s", shown.Label().c_str());
    else
      ImGui::Text("%s  (for %s)", shown.Label().c_str(), g_index[size_t(s.original)].Label().c_str());
    ImGui::PopID();
  }
  if (!g_slots.empty()) {
    if (ImGui::Button("Everyone back")) {
      for (size_t i = 0; i < g_slots.size(); ++i) g_asks.emplace_back(int(i), 0);
      g_wake.notify_one();
    }
    ImGui::TextDisabled("Face, skin, shoes and HUD name, from the same team, where the face fits.");
    ImGui::TextDisabled("Ratings, height and announcer call change too.");
    ImGui::TextDisabled("(Shoes stay when a teammate on court wears the same ones.)");
    ImGui::TextDisabled("Pad: Share + up = next player for the marked one, + down = mark the next.");
  }
}
