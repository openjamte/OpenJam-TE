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
#include <rex/ui/immediate_drawer.h>

#include "guest_base.h"
#include "host.h"
#include "inflate.h"
#include "stat_store.h"
#include "body_scale.h"
#include "settings.h"
#include "jersey.h"
#include "camera.h"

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
// kJersey: the uniform picture (jersey and shorts, the team's lettering on it), shared by
// teammates - so changing it puts both players on that side in the new kit.
enum Kind { kHead, kBody, kShoes, kName, kModel, kJersey, kKinds };
const char* const kKindNames[kKinds] = {"face", "body", "shoes", "name", "build", "uniform"};

struct Player {
  int id = 0, team = 0;
  std::string first, last, key, name_tex;
  std::vector<std::array<std::string, 4>> packs;   // head, body, shoes, jersey per uniform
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
        std::array<std::string, 4> t;   // (older indexes: no jersey)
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
  // 32 bytes from a quarter and three eighths in - inside the full-size image (which is at
  // least half of any texture here; the smaller levels can be elsewhere) - as last seen /
  // written: both still there = still it
  std::string snap;
  void Snap() {
    snap.assign(reinterpret_cast<const char*>(Base() + at + layout.length / 4), 32);
    snap.append(reinterpret_cast<const char*>(Base() + at + layout.length / 8 * 3), 32);
  }
  bool Still() const {
    return snap.size() == 64 && std::memcmp(Base() + at + layout.length / 4, snap.data(), 32) == 0 &&
           std::memcmp(Base() + at + layout.length / 8 * 3, snap.data() + 32, 32) == 0;
  }
};

// One player on court.
struct Slot {
  int original = -1, shown = -1;   // index players
  int pack = 0;                    // which uniform
  int tex[kKinds] = {-1, -1, -1, -1, -1, -1};   // into g_loaded
  int stat_id = -1;                // the player's slot in the match's ratings (-1 = not found yet)
  int peek_prev = -1, peek_next = -1;   // who a step back / on would bring (the faces under the HUD)
  int written = 0;                 // the kinds (1 << kind) the last swap wrote: kept that way
  std::string kit_own;             // the kit being worn when the match started (going back)
};

std::mutex g_lock;
std::vector<Player> g_index;
std::vector<Loaded> g_loaded;
std::vector<Slot> g_slots;
std::string g_status = "Start a match to swap players.";
std::deque<std::pair<int, int>> g_asks;   // (slot, step +1 / -1, 0 = back)
std::condition_variable g_wake;
int g_selected = 0;                 // the row the pad works on
bool g_user_marked = false;         // picked with mark next/previous (else: follow your player)

// Until a player is picked by hand, the pad works on the one you control: the HUD's P1 slot,
// whose name bar is stat_id 0 or 1 (your side's bars come first).
void FollowYours() {
  if (g_user_marked) return;
  const int hud = NbaCameraYourHudSlot();
  const int want = hud >= 0 ? hud : 0;
  for (size_t i = 0; i < g_slots.size(); ++i)
    if (g_slots[i].stat_id == want) {
      g_selected = int(i);
      return;
    }
}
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
size_t g_loose_best = 0;   // the most samples any page matched in the last FindLoose (logs)
std::vector<uint32_t> FindLoose(const std::vector<uint8_t>& px) {
  g_loose_best = 0;
  std::vector<uint32_t> found;
  if (px.size() < 0x2000) return found;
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
  if (at.size() < 10) return found;
  uint8_t* base = Base();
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
          if (n + (at.size() - i - 1) < 10) break;   // can't make 10
        }
        if (n >= 10) found.push_back(uint32_t(p));
        g_loose_best = std::max(g_loose_best, n);
      }
    }
    a = end > a ? end : a + 0x1000;
  }
  return found;
}

std::string TexOf(const Player& p, int pack, Kind k) {
  if (k == kName) return p.name_tex;
  if (k == kModel) return p.model;
  if (p.packs.empty()) return "";
  return p.packs[size_t(std::min<int>(pack, int(p.packs.size()) - 1))][size_t(k == kJersey ? 3 : k)];
}

// Is the page at `at` this name? A name texture is mostly blank, and blank stretches are the
// same in every name, so a sample or two can name a page wrongly (measured: the HUD's copies
// match their own file in every non-blank block of the full-size image, the next-best other
// name in about 40%). The share of the file's non-blank blocks memory has. g_lock held.
struct NameRef {
  std::vector<uint8_t> image;   // the full-size image's bytes as the file has them
  std::vector<uint32_t> keep;   // offsets of its non-blank 16-byte blocks
};
std::map<std::string, NameRef> g_name_refs;

float NameScore(uint32_t at, const std::string& name) {
  auto it = g_name_refs.find(name);
  if (it == g_name_refs.end()) {
    NameRef r;
    const std::vector<uint8_t> file = g_hud_ast.Read(name);
    const Xpr x = Parse(file);
    if (x.ok) {
      const uint32_t len = x.mips ? x.mips : x.length;
      r.image.assign(file.begin() + x.data, file.begin() + x.data + len);
      std::map<std::string, int> count;   // the blank block: the commonest
      for (uint32_t o = 0; o + 16 <= len; o += 16) ++count[std::string(r.image.begin() + o, r.image.begin() + o + 16)];
      std::string blank;
      int most = 0;
      for (const auto& [b, n] : count)
        if (n > most) { most = n; blank = b; }
      for (uint32_t o = 0; o + 16 <= len; o += 16)
        if (std::memcmp(r.image.data() + o, blank.data(), 16) != 0) r.keep.push_back(o);
    }
    it = g_name_refs.emplace(name, std::move(r)).first;
  }
  const NameRef& r = it->second;
  if (r.keep.empty()) return 0;
  const uint8_t* m = Base() + at;
  size_t same = 0;
  for (const uint32_t o : r.keep) same += std::memcmp(m + o, r.image.data() + o, 16) == 0;
  return float(same) / float(r.keep.size());
}

// Find the players on court from the faces in memory. g_lock held.
void Survey() {
  const uint64_t t0 = NbaNowMs();
  const auto pages = ScanPages();
  // keep what we already know about textures still there (so a swap isn't forgotten: a page
  // we wrote another player's pixels to no longer looks like its own texture)
  std::vector<Loaded> loaded;
  for (const Loaded& old : g_loaded)
    if ((old.shows != old.own || old.loose) && old.Still() &&
        // a name is mostly blank, so two small samples can't tell one name from another
        (!EndsWith(old.own, "_NAME_TEX") || NameScore(old.at, old.shows) >= 0.8f))
      loaded.push_back(old);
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
  // name pages the quick scan named wrongly (see NameScore): dropped (the slow search below
  // finds them again under the right name)
  for (size_t i = 0; i < loaded.size();) {
    const Loaded& l = loaded[i];
    if (EndsWith(l.own, "_NAME_TEX") && l.shows == l.own && NameScore(l.at, l.own) < 0.8f) {
      if (NbaEnvOn("NBAJAM_SWAP_LOG")) REXLOG_INFO("player swap: 0x{:08X} isn't {} - dropped", l.at, l.own);
      loaded.erase(loaded.begin() + long(i));
    } else {
      ++i;
    }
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
  // Players by their faces first; then, for any still unfound, by their bodies - a face from
  // dlc_textures (OpenJam's DLC faces, put in by name at load) isn't the archive's picture, so
  // its fingerprint never matches memory, while the body is the archive's. A body can be shared
  // (look-alikes), so it only counts when the player's team and number are this match's.
  for (int pass = 0; pass < 2; ++pass)
  for (size_t li = 0; li < loaded.size(); ++li) {
    const std::string& n = loaded[li].own;
    const int part = pass == 0 ? 0 : 1;      // pack item: 0 head, 1 body
    if (!EndsWith(n, pass == 0 ? "_HEAD_DIF" : "_BODY_DIF")) continue;
    // whose face is it (a real roster player rather than a hidden copy, when there's a choice)
    // several roster entries can share a face (one player on two teams); the one this match
    // has - his team and number in a jersey record of the match - first, then a real roster
    // player rather than a hidden copy
    int who = -1, pack = 0, best = -1;
    for (size_t i = 0; i < g_index.size(); ++i)
      for (size_t k = 0; k < g_index[i].packs.size(); ++k) {
        if (g_index[i].packs[k][size_t(part)] != n) continue;
        if (pass == 1 && taken.count(int(i))) continue;   // (found by his face already)
        const Player& c = g_index[i];
        const int score = (c.extras.size() >= 6 && NbaJerseySlotOf(c.team, c.extras[5]) >= 0 ? 2 : 0) +
                          (c.extras.size() >= 6 && NbaJerseySlotByName(c.last, c.extras[5]) >= 0 ? 2 : 0) +
                          (c.team != 99 ? 1 : 0);
        if (score > best) {
          best = score;
          who = int(i);
          pack = int(k);
        }
      }
    if (who < 0 || taken.count(who)) continue;
    if (pass == 1 && best < 2) continue;      // a body alone: only with the match's team / number
    taken.insert(who);
    // home and away share the face: the pack whose uniform is the one loaded
    for (size_t k = 0; k < g_index[size_t(who)].packs.size(); ++k) {
      const std::string& uniform = g_index[size_t(who)].packs[k][3];
      if (!uniform.empty() && g_index[size_t(who)].packs[k][size_t(part)] == n && find(uniform) >= 0) {
        pack = int(k);
        break;
      }
    }
    Slot s;
    s.original = who;
    s.pack = pack;
    for (const Slot& old : g_slots)
      if (old.original == who) {
        s.shown = old.shown;
        s.stat_id = old.stat_id;
        s.written = old.written;
        s.kit_own = old.kit_own;
      }
    if (s.shown < 0) s.shown = who;
    for (int k = 0; k < kKinds; ++k) s.tex[k] = find(TexOf(g_index[size_t(who)], pack, Kind(k)));
    slots.push_back(s);
  }
  // The match's own record of who is in each of its four slots (roster row, from the jersey
  // set-up): any slot the pictures above didn't find gets its player from there, with whatever
  // of his textures are in memory (a swap writes those and the ratings; a picture not found -
  // a DLC face - stays as it is). So every player on court can be changed.
  for (int ms = 0; ms < 4; ++ms) {
    const int row = NbaJerseyRowOf(ms);
    if (row < 0) continue;
    int who = -1;
    for (size_t i = 0; i < g_index.size(); ++i)
      if (g_index[i].id == row) who = int(i);
    if (who < 0 || taken.count(who)) continue;
    // already found by a picture? (its match slot isn't set yet: worked out as it will be, from
    // his team and number, else his back name and number)
    bool have = false;
    for (const Slot& sl : slots) {
      const Player& o = g_index[size_t(sl.original)];
      const int num = o.extras.size() >= 6 ? o.extras[5] : -1;
      int at = sl.stat_id;
      if (at < 0 && num >= 0) at = NbaJerseySlotOf(o.team, num);
      if (at < 0) at = NbaJerseySlotByName(o.last, num);
      if (at == ms) have = true;
    }
    if (have) continue;
    const Player& pl = g_index[size_t(who)];
    // the same face found above under another roster entry (a player listed twice, e.g. a
    // hidden copy with another spelling): that row is this one - the match's record wins
    const std::string& face = pl.packs.empty() ? std::string() : pl.packs[0][0];
    bool same = false;
    for (Slot& sl : slots) {
      const Player& o = g_index[size_t(sl.original)];
      if (face.empty() || o.packs.empty() || o.packs[0][0] != face) continue;
      if (sl.shown == sl.original) sl.shown = who;
      sl.original = who;
      sl.stat_id = ms;
      same = true;
      break;
    }
    taken.insert(who);
    if (same) continue;
    Slot s;
    s.original = who;
    const int home = NbaJerseyHomeOf(ms);
    s.pack = pl.packs.size() > 1 && home >= 0 ? (home ? 1 : 0) : 0;   // packs: away, home
    for (const Slot& old : g_slots)
      if (old.original == who) {
        s.shown = old.shown;
        s.written = old.written;
        s.kit_own = old.kit_own;
      }
    if (s.shown < 0) s.shown = who;
    s.stat_id = ms;
    for (int k = 0; k < kKinds; ++k) s.tex[k] = find(TexOf(pl, s.pack, Kind(k)));
    slots.push_back(s);
  }
  // Names by more of their pixels: the HUD's own copy of a name can differ in part from its
  // file (the one under P1 always does), while a copy left from the screens before the match
  // matches it exactly - so the samples alone can find only the copy that isn't drawn. Every
  // copy is kept (a swap writes them all). The slow search: at most every 20 s a name, and
  // always just before a swap.
  for (Slot& sl : slots) {
    const std::string want = g_index[size_t(sl.original)].name_tex;
    if (want.empty()) continue;
    static std::map<std::string, uint64_t> tried;
    if (g_asks.empty() && tried.count(want) && NbaNowMs() - tried[want] < 20000) continue;
    tried[want] = NbaNowMs();
    const std::vector<uint8_t> file = g_hud_ast.Read(want);
    const Xpr x = Parse(file);
    if (!x.ok) continue;
    // the full-size image only: the smaller levels can be elsewhere
    const std::vector<uint8_t> px(file.begin() + x.data, file.begin() + x.data + (x.mips ? x.mips : x.length));
    const std::vector<uint32_t> copies = FindLoose(px);
    if (NbaEnvOn("NBAJAM_SWAP_LOG"))
      REXLOG_INFO("player swap: {}: {} copies by its pixels (best page {} of 16 samples)", want, copies.size(),
                  g_loose_best);
    for (const uint32_t at : copies) {
      bool known = false;
      for (const Loaded& l : loaded) known = known || l.at == at;
      if (known || NameScore(at, want) < 0.8f) continue;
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
      if (sl.tex[kName] < 0) sl.tex[kName] = int(loaded.size()) - 1;
      REXLOG_INFO("player swap: {} found by its pixels at 0x{:08X}", want, at);
    }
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
  if (changed) g_user_marked = false;   // a new match: back to following your player
  FollowYours();                        // (so the panel and the faces show who the pad works on)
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
  // Most, not all, of it: what's loaded can be a twin of the texture it was found as (the same
  // full-size image - LeBron's home and away faces, a stock body under many players' names) whose
  // smaller levels differ a little. The share of 16-byte blocks the same, over the first 32 KB.
  const uint32_t span = std::min<uint32_t>(len, 0x8000);
  uint8_t* base = Base();
  auto readable = [&](uint64_t a) {
    MEMORY_BASIC_INFORMATION mbi{};
    return VirtualQuery(base + a, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT &&
           !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
           reinterpret_cast<uint8_t*>(mbi.BaseAddress) + mbi.RegionSize >= base + a + len;
  };
  // only blocks with something in them (a blank stretch is the same in any texture)
  std::map<std::string, int> count;
  for (uint32_t o = 0; o < span; o += 16) ++count[std::string(reinterpret_cast<const char*>(want + o), 16)];
  std::string blank;
  int most = 0;
  for (const auto& [b, n] : count)
    if (n > most) { most = n; blank = b; }
  std::vector<uint32_t> keep;
  for (uint32_t o = 0; o < span; o += 16)
    if (std::memcmp(want + o, blank.data(), 16) != 0) keep.push_back(o);
  if (keep.size() < 16) return 0;   // next to nothing to go by
  auto score = [&](uint64_t a) {
    uint32_t same = 0;
    for (const uint32_t o : keep) same += std::memcmp(base + a + o, want + o, 16) == 0;
    return float(same) / float(keep.size());
  };
  const uint64_t next = uint64_t(l.at) + l.layout.data + sx.mips;
  if (readable(next) && score(next) >= 0.6f) return uint32_t(next);
  // elsewhere (only with enough to go by): pages where any of four non-blank blocks match, scored
  if (keep.size() < 128) return 0;
  uint32_t probe[4];
  for (int i = 0; i < 4; ++i) probe[i] = keep[keep.size() * size_t(i) / 4];
  uint64_t best = 0;
  float best_score = 0.6f;
  int good = 0;
  const uint64_t lo = l.at & 0xE0000000u, hi = lo + 0x20000000ull;   // the same view of memory
  for (uint64_t a = lo; a < hi;) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(base + a, &mbi, sizeof(mbi))) break;
    const uint64_t start = uint64_t(reinterpret_cast<uint8_t*>(mbi.BaseAddress) - base);
    const uint64_t end = std::min<uint64_t>(start + mbi.RegionSize, hi);
    if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
      for (uint64_t x = (std::max(start, a) + 0xFFF) & ~0xFFFull; x + len <= end; x += 0x1000) {
        bool hit = false;
        for (const uint32_t o : probe) hit = hit || std::memcmp(base + x + o, want + o, 16) == 0;
        if (!hit) continue;
        const float sc = score(x);
        if (sc >= 0.6f) ++good;
        // the best; between equals, the nearest
        auto dist = [&](uint64_t v) { return v > l.at ? v - l.at : l.at - v; };
        if (sc > best_score || (sc == best_score && best && dist(x) < dist(best))) {
          best_score = sc;
          best = x;
        }
      }
    if (end <= a) break;
    a = end;
  }
  if (good > 1) REXLOG_INFO("player swap: {} smaller levels found {} times, the best used", l.own, good);
  return uint32_t(best);
}

// Put player `to`'s pictures on slot `s`. g_lock held. Returns what changed, for the log.
std::atomic<bool> g_uniforms{true};   // the uniform follows the player swapped in (swap.uniforms)

std::string Apply(Slot& s, int to, bool textures_only = false) {
  const Player& p = g_index[size_t(to)];
  std::string done;
  auto* kernel = rex::system::kernel_state();
  // The build (body vertices: the other build's vertex block, byte for byte); NBAJAM_SWAP_BUILD=0
  // turns it off. (It was off, blamed for players losing their legs - that was the face write
  // running past the face, fixed in FindMips. A player drawn plain white now and then is the
  // emulator's, not this: it happens with no swap at all.)
  static const bool builds = NbaEnv("NBAJAM_SWAP_BUILD") != "0";
  static const std::string skip_kinds = NbaEnv("NBAJAM_SWAP_SKIP");   // tests: face, body, shoes, name
  if (!textures_only) s.written = 0;
  for (int k = 0; k < kKinds; ++k) {
    if (s.tex[k] < 0) continue;
    if (k == kModel && !builds) continue;
    if (skip_kinds.find(kKindNames[k]) != std::string::npos) continue;
    Loaded& l = g_loaded[size_t(s.tex[k])];
    if (!l.layout.ok) continue;
    // shoes and builds another player on court has too are left alone (one copy is loaded per
    // match and drawn for everyone using it, so they'd change on both)
    if (k == kJersey && !g_uniforms) continue;
    if (k == kShoes || k == kModel) {
      bool shared = false;
      for (const Slot& o : g_slots)
        if (&o != &s && o.tex[k] == s.tex[k]) shared = true;
      if (shared) continue;
    }
    std::string want = TexOf(p, s.pack, Kind(k));
    if (k == kJersey) {   // his kit of the kind being worn (home / away)
      const char* suffix = EndsWith(l.own, "_HOME_CM") ? "_HOME_CM" : EndsWith(l.own, "_AWAY_CM") ? "_AWAY_CM" : "";
      for (const auto& pk : p.packs)
        if (*suffix && EndsWith(pk[3], suffix)) want = pk[3];
      if (to == s.original && !s.kit_own.empty()) want = s.kit_own;   // back: the kit he was wearing
    }
    if (want.empty()) continue;
    bool all_show = want == l.shows;
    for (const Loaded& c : g_loaded)
      if (c.own == l.own && c.shows != want && k != kModel) all_show = false;
    if (all_show) continue;
    const std::vector<uint8_t> file = ArchiveFor(Kind(k)).Read(want);
    const Xpr x = k == kModel ? ParseGeo(file) : Parse(file);
    if (!x.ok || x.length != l.layout.length || x.shape != l.layout.shape) {
      REXLOG_INFO("player swap: {} {} doesn't fit {} - left as it was", kKindNames[k], want, l.own);
      continue;
    }
    // Every copy: a texture can be in memory twice (the HUD's names: one left from the screens
    // before the match, one the HUD draws), and which one a survey meets first is chance.
    std::vector<Loaded*> copies{&l};
    if (k != kModel)
      for (Loaded& c : g_loaded)
        if (&c != &l && c.own == l.own && c.shows != want && c.layout.length == l.layout.length &&
            c.layout.shape == l.layout.shape)
          copies.push_back(&c);
    std::vector<uint8_t> showing_file;   // the old picture's file (to find the smaller levels by)
    for (Loaded* c : copies) {
      // The full-size image is where the texture was found; the smaller levels are written only
      // where they really are (writing the file's whole length from the image ran over whatever
      // the game had put after it - other players' legs, for one).
      const uint32_t at = c->at + c->layout.data;
      const uint32_t image = (k == kModel || !x.mips) ? x.length : x.mips;
      if (x.mips && !c->mips && !c->no_mips) {
        const std::vector<uint8_t> showing = ArchiveFor(Kind(k)).Read(c->shows);
        c->mips = FindMips(*c, showing, Parse(showing));
        // what's loaded may be a twin (the same full-size image under another name) whose smaller
        // levels differ: try theirs
        if (!c->mips && c->shows == c->own) {
          const Print* me = nullptr;
          for (const Print& pr : g_prints)
            if (pr.name == c->own) me = &pr;
          int tries = 0;   // a stock body has dozens: a few are enough
          for (const Print& pr : g_prints) {
            if (c->mips || !me || tries >= 12 || pr.name == me->name || pr.length != me->length || pr.at1 != me->at1 ||
                pr.at2 != me->at2 || pr.s1 != me->s1 || pr.s2 != me->s2)
              continue;
            ++tries;
            const std::vector<uint8_t> twin = ArchiveFor(Kind(k)).Read(pr.name);
            c->mips = FindMips(*c, twin, Parse(twin));
          }
        }
        c->no_mips = !c->mips;
        if (!c->mips)
          REXLOG_INFO("player swap: {}'s smaller levels not found - only its full-size image changes", c->own);
      }
      std::memcpy(Base() + at, file.data() + x.data, image);
      if (kernel && kernel->memory()) kernel->memory()->InvalidateHostWrite(at, image);
      if (x.mips && c->mips) {
        std::memcpy(Base() + c->mips, file.data() + x.data + x.mips, x.length - x.mips);
        if (kernel && kernel->memory()) kernel->memory()->InvalidateHostWrite(c->mips, x.length - x.mips);
      }
      if (NbaEnvOn("NBAJAM_SWAP_LOG"))
        REXLOG_INFO("player swap: wrote {} {} over {}: image 0x{:08X}..0x{:08X}, smaller levels at 0x{:08X}",
                    kKindNames[k], want, c->own, at, at + image, c->mips);
      c->shows = want;
      c->Snap();
    }
    s.written |= 1 << k;
    if (k == kJersey)   // shared: the last swap to write it owns it (no two swaps rewriting it in turn)
      for (Slot& o : g_slots)
        if (&o != &s && o.tex[kJersey] == s.tex[kJersey]) o.written &= ~(1 << kJersey);
    done += std::string(done.empty() ? "" : ", ") + kKindNames[k];
  }
  if (textures_only) return done;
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
      // the jersey: number and back name (drawn again by the game's own jersey code)
      static const bool numbers = NbaEnv("NBAJAM_SWAP_NUMBER") != "0";
      if (numbers && p.extras.size() >= 6 && skip.find("number") == std::string::npos &&
          NbaJerseyKnown(s.stat_id)) {
        NbaJerseySet(s.stat_id, p.extras[5], p.last.empty() ? p.first : p.last);
        done += ", number";
      }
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
// Where the players swapped in come from, per side of the court (the HUD's left pair, match
// slots 0-1, and its right pair, 2-3): -1 the player's own team, else that team's id (the F10
// panel's "Swap in from"; saved as swap.pool_team.left / .right).
std::atomic<int> g_pool_team[2] = {-1, -1};
int SideOf(const Slot& s) { return s.stat_id < 0 ? -1 : s.stat_id >= 2 ? 1 : 0; }

int Next(const Slot& s, int step) {
  // the chosen team, with the player himself in it (so he can be gone back to); his own team
  // when none is chosen or the chosen one has no players in this roster
  const int side = SideOf(s);
  int team = side < 0 ? -1 : g_pool_team[side].load();
  std::vector<int> roster;
  if (team >= 0)
    for (size_t i = 0; i < g_index.size(); ++i)
      if (g_index[i].team == team) roster.push_back(int(i));
  if (roster.empty()) {
    // his own team: the one he plays for in this match (a player can be in a team's line-up
    // without that being his roster team), else his roster team
    team = NbaJerseyTeamOf(s.stat_id);
    if (team >= 0)
      for (size_t i = 0; i < g_index.size(); ++i)
        if (g_index[i].team == team) roster.push_back(int(i));
    if (roster.size() < 2) roster.clear();
    else if (std::find(roster.begin(), roster.end(), s.original) == roster.end()) roster.insert(roster.begin(), s.original);
  }
  if (roster.empty()) {
    team = g_index[size_t(s.original)].team;
    for (size_t i = 0; i < g_index.size(); ++i)
      if (g_index[i].team == team) roster.push_back(int(i));
  } else if (std::find(roster.begin(), roster.end(), s.original) == roster.end()) {
    roster.insert(roster.begin(), s.original);
  }
  if (roster.size() < 2) return s.shown;
  auto at = std::find(roster.begin(), roster.end(), s.shown);
  int i = at == roster.end() ? 0 : int(at - roster.begin());
  for (size_t tries = 0; tries < roster.size(); ++tries) {
    i = (i + step + int(roster.size())) % int(roster.size());
    const int cand = roster[size_t(i)];
    if (cand == s.shown) continue;   // (round to him again: no one else here - try further)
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
  // Nobody free in that team (a two-man team, both on court): anyone in the game - every
  // roster player but the hidden ones - so each of the four can always be changed.
  {
    std::vector<int> all;
    for (size_t i = 0; i < g_index.size(); ++i)
      if (g_index[i].team != 99 || int(i) == s.original) all.push_back(int(i));
    // players whose face fits first; failing that anyone (the face then stays as it is - the
    // writer leaves a picture that doesn't fit - and the rest changes)
    for (int need_fit = 1; need_fit >= 0 && all.size() >= 2; --need_fit) {
      auto it = std::find(all.begin(), all.end(), s.shown);
      int j = it == all.end() ? 0 : int(it - all.begin());
      for (size_t tries = 0; tries < all.size(); ++tries) {
        j = (j + step + int(all.size())) % int(all.size());
        const int cand = all[size_t(j)];
        if (cand == s.shown) continue;
        if (need_fit && s.tex[kHead] >= 0 && cand != s.original) {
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
    }
  }
  return s.shown;
}

// ------------------------------------------------------------------ faces under the HUD
// A face texture is a sheet of photo heads (4 x 2 cells: expressions, then turned ones); the
// first cell of the second row is the plain front-on head - a ready-made portrait.
constexpr int kPortrait = 96;   // pixels square
std::map<std::string, std::vector<uint8_t>> g_portraits;   // face texture -> RGBA (empty = none)

// Xenos 2D tiling: block (x, y) -> its index in memory; lb = log2 of a block's bytes (4: DXT3/5, 3: DXT1)
uint32_t TiledBlock(uint32_t x, uint32_t y, uint32_t blocks_wide, uint32_t lb = 4) {
  const uint32_t aw = (blocks_wide + 31) & ~31u;
  const uint32_t macro = ((x >> 5) + (y >> 5) * (aw >> 5)) << (lb + 7);
  const uint32_t micro = ((x & 7) + ((y & 6) << 2)) << lb;
  uint32_t a = macro + ((micro & ~15u) << 1) + (micro & 15) + ((y & 8) << (3 + lb)) + ((y & 1) << 4);
  a = ((a & ~511u) << 3) + ((a & 448) << 2) + (a & 63) + ((y & 16) << 7) +
      (((((y & 8) >> 2) + (x >> 3)) & 3) << 6);
  return a >> lb;
}

void DecodeDxt5(const uint8_t* b, uint8_t out[16][4]) {   // b: 16 bytes, little-endian (DDS order)
  uint8_t al[8] = {b[0], b[1], 0, 0, 0, 0, 0, 0};
  if (al[0] > al[1]) {
    for (int i = 2; i < 8; ++i) al[i] = uint8_t(((8 - i) * al[0] + (i - 1) * al[1]) / 7);
  } else {
    for (int i = 2; i < 6; ++i) al[i] = uint8_t(((6 - i) * al[0] + (i - 1) * al[1]) / 5);
    al[6] = 0;
    al[7] = 255;
  }
  uint64_t abits = 0;
  for (int i = 0; i < 6; ++i) abits |= uint64_t(b[2 + i]) << (8 * i);
  const uint16_t c0 = uint16_t(b[8] | b[9] << 8), c1 = uint16_t(b[10] | b[11] << 8);
  int col[4][3];
  auto rgb = [](uint16_t c, int* o) {
    o[0] = ((c >> 11) & 31) * 255 / 31;
    o[1] = ((c >> 5) & 63) * 255 / 63;
    o[2] = (c & 31) * 255 / 31;
  };
  rgb(c0, col[0]);
  rgb(c1, col[1]);
  for (int k = 0; k < 3; ++k) {
    col[2][k] = (2 * col[0][k] + col[1][k]) / 3;
    col[3][k] = (col[0][k] + 2 * col[1][k]) / 3;
  }
  const uint32_t cbits = uint32_t(b[12] | b[13] << 8 | b[14] << 16 | uint32_t(b[15]) << 24);
  for (int i = 0; i < 16; ++i) {
    const int ci = (cbits >> (2 * i)) & 3;
    out[i][0] = uint8_t(col[ci][0]);
    out[i][1] = uint8_t(col[ci][1]);
    out[i][2] = uint8_t(col[ci][2]);
    out[i][3] = al[(abits >> (3 * i)) & 7];
  }
}

// The portrait out of a face file (8-in-16 swapped DXT5 base level, tiled as the stock faces
// are or linear as some mods' are), or empty.
std::vector<uint8_t> Portrait(const std::vector<uint8_t>& file) {
  const Xpr x = Parse(file);
  if (!x.ok) return {};
  const uint32_t desc = BE32(file.data() + 0x14) + 40;
  const bool tiled = desc + 4 <= file.size() && (BE32(file.data() + desc) & 0x80000000u);
  // byte order (fetch constant dword 1, bits 6-7): 1 = 8-in-16 swapped (stock), 0 = as is (some mods')
  const uint32_t endian = desc + 8 <= file.size() ? (BE32(file.data() + desc + 4) >> 6) & 3 : 1;
  const uint32_t w = (x.shape & 0x1FFF) + 1, h = ((x.shape >> 13) & 0x1FFF) + 1;
  const uint32_t bw = w / 4, cw = w / 4, ch = h / 2;   // a cell is a quarter wide, half high
  if (w < 64 || h < 32) return {};
  if (uint64_t(x.data) + (uint64_t(TiledBlock(bw - 1, h / 4 - 1, bw)) + 1) * 16 > file.size()) return {};
  std::vector<uint32_t> sum(size_t(kPortrait) * kPortrait * 5, 0);   // r g b (alpha-weighted), a, count
  for (uint32_t by = ch / 4; by < h / 4; ++by)
    for (uint32_t bx = 0; bx < cw / 4; ++bx) {
      const size_t at = size_t(x.data) + size_t(tiled ? TiledBlock(bx, by, bw) : by * bw + bx) * 16;
      if (at + 16 > file.size()) continue;
      uint8_t blk[16];
      for (int i = 0; i < 16; i += 2) {
        blk[i] = file[at + i + (endian == 1 ? 1 : 0)];
        blk[i + 1] = file[at + i + (endian == 1 ? 0 : 1)];
      }
      uint8_t px[16][4];
      DecodeDxt5(blk, px);
      for (int i = 0; i < 16; ++i) {
        // the head fills the middle of its cell: 76% of it, a little above centre
        const float fx = (float(bx * 4 + (i & 3)) / float(cw) - 0.12f) / 0.76f;
        const float fy = (float(by * 4 + (i >> 2) - ch) / float(ch) - 0.06f) / 0.76f;
        if (fx < 0 || fy < 0 || fx >= 1 || fy >= 1) continue;
        const uint32_t ox = uint32_t(fx * kPortrait), oy = uint32_t(fy * kPortrait);
        uint32_t* o = &sum[(size_t(oy) * kPortrait + ox) * 5];
        const uint32_t a = px[i][3];
        o[0] += px[i][0] * a;
        o[1] += px[i][1] * a;
        o[2] += px[i][2] * a;
        o[3] += a;
        o[4] += 1;
      }
    }
  std::vector<uint8_t> rgba(size_t(kPortrait) * kPortrait * 4);
  for (size_t i = 0; i < size_t(kPortrait) * kPortrait; ++i) {
    const uint32_t* o = &sum[i * 5];
    for (int k = 0; k < 3; ++k) rgba[i * 4 + k] = uint8_t(o[3] ? o[k] / o[3] : 0);
    rgba[i * 4 + 3] = uint8_t(o[4] ? o[3] / o[4] : 0);
  }
  return rgba;
}

// A DXT colour block (8 bytes, little-endian): DXT1's can have a see-through fourth colour.
void DecodeColour(const uint8_t* b, uint8_t out[16][4], bool dxt1) {
  const uint16_t c0 = uint16_t(b[0] | b[1] << 8), c1 = uint16_t(b[2] | b[3] << 8);
  int col[4][4];
  auto rgb = [](uint16_t c, int* o) {
    o[0] = ((c >> 11) & 31) * 255 / 31;
    o[1] = ((c >> 5) & 63) * 255 / 63;
    o[2] = (c & 31) * 255 / 31;
    o[3] = 255;
  };
  rgb(c0, col[0]);
  rgb(c1, col[1]);
  if (dxt1 && c0 <= c1) {
    for (int k = 0; k < 3; ++k) col[2][k] = (col[0][k] + col[1][k]) / 2;
    col[2][3] = 255;
    col[3][0] = col[3][1] = col[3][2] = col[3][3] = 0;
  } else {
    for (int k = 0; k < 3; ++k) {
      col[2][k] = (2 * col[0][k] + col[1][k]) / 3;
      col[3][k] = (col[0][k] + 2 * col[1][k]) / 3;
    }
    col[2][3] = col[3][3] = 255;
  }
  const uint32_t bits = uint32_t(b[4] | b[5] << 8 | b[6] << 16 | uint32_t(b[7]) << 24);
  for (int i = 0; i < 16; ++i)
    for (int k = 0; k < 4; ++k) out[i][k] = uint8_t(col[(bits >> (2 * i)) & 3][k]);
}

// A texture file's full-size image as RGBA, w x h (DXT1 / DXT3 / DXT5, tiled or linear, 8-in-16
// swapped or not), or empty.
std::vector<uint8_t> Picture(const std::vector<uint8_t>& file, int* w_out, int* h_out) {
  const Xpr x = Parse(file);
  if (!x.ok) return {};
  const uint32_t desc = BE32(file.data() + 0x14) + 40;
  if (desc + 12 > file.size()) return {};
  const bool tiled = BE32(file.data() + desc) & 0x80000000u;
  const uint32_t d1 = BE32(file.data() + desc + 4);
  const uint32_t endian = (d1 >> 6) & 3, fmt = d1 & 0x3F;   // 18 DXT1, 19 DXT3, 20 DXT5
  const uint32_t bytes = fmt == 18 ? 8 : fmt == 19 || fmt == 20 ? 16 : 0;
  const uint32_t w = (x.shape & 0x1FFF) + 1, h = ((x.shape >> 13) & 0x1FFF) + 1;
  if (!bytes || w < 4 || h < 4 || w > 4096 || h > 4096 || (w & 3) || (h & 3)) return {};
  const uint32_t bw = w / 4, bh = h / 4;
  std::vector<uint8_t> rgba(size_t(w) * h * 4, 0);
  for (uint32_t by = 0; by < bh; ++by)
    for (uint32_t bx = 0; bx < bw; ++bx) {
      const size_t at = size_t(x.data) + size_t(tiled ? TiledBlock(bx, by, bw, bytes == 8 ? 3 : 4) : by * bw + bx) * bytes;
      if (at + bytes > file.size()) continue;
      uint8_t blk[16];
      for (uint32_t i = 0; i < bytes; i += 2) {
        blk[i] = file[at + i + (endian == 1 ? 1 : 0)];
        blk[i + 1] = file[at + i + (endian == 1 ? 0 : 1)];
      }
      uint8_t px[16][4];
      if (fmt == 20) {
        DecodeDxt5(blk, px);
      } else if (fmt == 18) {
        DecodeColour(blk, px, true);
      } else {
        DecodeColour(blk + 8, px, false);
        for (int i = 0; i < 16; ++i) px[i][3] = uint8_t(((blk[i / 2] >> (4 * (i & 1))) & 15) * 17);
      }
      for (int i = 0; i < 16; ++i)
        std::memcpy(&rgba[(size_t(by * 4 + (i >> 2)) * w + bx * 4 + (i & 3)) * 4], px[i], 4);
    }
  *w_out = int(w);
  *h_out = int(h);
  return rgba;
}

int Next(const Slot& s, int step);

// After a survey or a swap: who's either side of each slot, its HUD place, and their portraits.
// g_lock held.
void Prepare() {
  for (Slot& s : g_slots) {
    s.peek_prev = Next(s, -1);
    s.peek_next = Next(s, 1);
    const Player& o = g_index[size_t(s.original)];
    if (s.shown == s.original && o.ratings.size() == 10) {   // (a new match can put them elsewhere)
      float want[10];
      for (int k = 0; k < 10; ++k) want[k] = float(o.ratings[size_t(k)]) / 10.0f;
      const int id = NbaStatFindPlayer(want);
      if (id >= 0) s.stat_id = id;
    }
    // not by the ratings (two alike, or the match's differ from the roster's): by his team and
    // jersey number in the match's jersey records
    if (s.stat_id < 0 && o.extras.size() >= 6) s.stat_id = NbaJerseySlotOf(o.team, o.extras[5]);
    if (s.stat_id < 0) s.stat_id = NbaJerseySlotByName(o.last, o.extras.size() >= 6 ? o.extras[5] : -1);
    // the kit: players wear their match team's, not the one in their own pack - the loaded
    // uniform (512 x 512) for his side's home / away
    if (s.tex[kJersey] < 0 && s.stat_id >= 0) {
      const int home = NbaJerseyHomeOf(s.stat_id);
      const char* suffix = home == 1 ? "_HOME_CM" : home == 0 ? "_AWAY_CM" : nullptr;
      for (size_t li = 0; suffix && li < g_loaded.size() && s.tex[kJersey] < 0; ++li) {
        const Loaded& l = g_loaded[li];
        bool shoe = false;   // shoes' pictures end _CM too
        for (const Player& p : g_index)
          for (const auto& pk : p.packs) shoe = shoe || pk[2] == l.own;
        if (EndsWith(l.own, suffix) && !shoe && l.layout.shape == ((511u) | (511u << 13))) {
          s.tex[kJersey] = int(li);
          if (s.kit_own.empty()) {
            s.kit_own = l.shows;
            if (NbaEnvOn("NBAJAM_SWAP_LOG"))
              REXLOG_INFO("player swap: match slot {} ({}) wears {}", s.stat_id, home ? "home" : "away", l.own);
          }
        }
      }
    }
    for (const int who : {s.peek_prev, s.shown, s.peek_next}) {
      if (who < 0) continue;
      const std::string face = TexOf(g_index[size_t(who)], s.pack, kHead);
      if (face.empty() || g_portraits.count(face)) continue;
      g_portraits[face] = Portrait(g_players_ast.Read(face));
    }
  }
}

// A swapped player whose pictures the game has put back (or loaded afresh somewhere else - the
// HUD's names now and then): write them again. g_lock held.
void Heal() {
  for (Slot& s : g_slots) {
    if (s.shown == s.original || !s.written) continue;
    int stale = 0, kinds = 0;
    for (int k = 0; k < kKinds; ++k)   // (not the kit: shared, and chosen by home / away, not by pack)
      if (k != kJersey && (s.written & (1 << k)) && s.tex[k] >= 0) {
        ++kinds;
        const std::string want = TexOf(g_index[size_t(s.shown)], s.pack, Kind(k));
        const std::string& own = g_loaded[size_t(s.tex[k])].own;
        bool gone = false;
        for (const Loaded& c : g_loaded) gone = gone || (c.own == own && c.shows != want);
        if (gone) ++stale;
      }
    if (!stale) continue;
    // all of them back: most likely a new match loaded the players afresh - the whole swap
    // again (stats too, the player's slot looked for anew); some: just the pictures
    const bool all = stale == kinds;
    if (all) s.stat_id = -1;
    const int written = s.written;
    const std::string what = Apply(s, s.shown, !all);
    if (!all) s.written |= written;
    if (!what.empty())
      REXLOG_INFO("player swap: {}'s {} had gone back - written again", g_index[size_t(s.shown)].Label(), what);
  }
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
      Heal();
      Prepare();
      surveyed = now;
    }
    while (!g_asks.empty()) {
      const auto [si, step] = g_asks.front();
      g_asks.pop_front();
      if (si < 0 || si >= int(g_slots.size())) continue;
      Slot& s = g_slots[size_t(si)];
      const int to = step == 0 ? s.original : Next(s, step);
      if (to == s.shown) {
        g_note = "No one else to swap in for " + g_index[size_t(s.shown)].Label();
        g_note_at = NbaNowMs();
        REXLOG_INFO("player swap: no one else for {} (side {})", g_index[size_t(s.shown)].Label(), SideOf(s));
        continue;
      }
      const uint64_t t0 = NbaNowMs();
      const std::string what = Apply(s, to);
      g_note = to == s.original ? g_index[size_t(to)].Label() + " is back"
                                : g_index[size_t(to)].Label() + " in for " + g_index[size_t(s.original)].Label();
      if (what.empty()) g_note += " (nothing fitted)";
      g_note_at = NbaNowMs();
      REXLOG_INFO("player swap: {} -> {} ({}; {} ms)", g_index[size_t(s.original)].Label(),
                  g_index[size_t(to)].Label(), what.empty() ? "nothing fitted" : what, NbaNowMs() - t0);
      Prepare();
    }
  }
}

std::atomic<bool> g_started{false};

void Start() {
  if (g_started.exchange(true)) return;
  {   // NBAJAM_SWAP_POOL="left,right" team ids (tests)
    const std::string v = NbaEnv("NBAJAM_SWAP_POOL");
    if (!v.empty()) {
      g_pool_team[0] = std::atoi(v.c_str());
      const size_t c = v.find(',');
      g_pool_team[1] = c == std::string::npos ? -1 : std::atoi(v.c_str() + c + 1);
    }
  }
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
        if (slot < 0) {   // slot -1: as from the pad (dir +1 / -1 swap, 10 / 11 mark next / previous)
          NbaPlayerSwapPeek();
          NbaPlayerSwapPad(dir);
        } else {
          NbaPlayerSwapAsk(slot, dir);
        }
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
    if (what == kSwapMarkNext || what == kSwapMarkPrevious) {   // another player on court
      // in the HUD's order, left to right (players not placed yet after)
      std::vector<int> order(g_slots.size());
      for (size_t i = 0; i < order.size(); ++i) order[i] = int(i);
      std::stable_sort(order.begin(), order.end(), [](int a, int b) {
        const int x = g_slots[size_t(a)].stat_id, y = g_slots[size_t(b)].stat_id;
        return (x < 0 ? 99 : x) < (y < 0 ? 99 : y);
      });
      FollowYours();   // the first press moves on from your player
      g_user_marked = true;
      const int n = int(order.size());
      const int at = int(std::find(order.begin(), order.end(), g_selected) - order.begin()) % n;
      g_selected = order[size_t((at + (what == kSwapMarkNext ? 1 : n - 1)) % n)];
      g_note = "Swapping: " + g_index[size_t(g_slots[size_t(g_selected)].shown)].Label();
      g_note_at = NbaNowMs();
      return;
    }
    FollowYours();
    g_selected = std::min(g_selected, int(g_slots.size()) - 1);
    g_asks.emplace_back(g_selected, what);
  }
  g_wake.notify_one();
}

void NbaPlayerSwapNote() {
  // the worker can hold g_lock for a while (a survey): never wait for it here, every frame
  static std::string note;
  static uint64_t note_at = 0;
  {
    std::unique_lock<std::mutex> g(g_lock, std::try_to_lock);
    if (g.owns_lock()) {
      note = g_note;
      note_at = g_note_at;
    }
  }
  if (note.empty() || NbaNowMs() - note_at > 2500) return;
  const ImVec2 ds = ImGui::GetIO().DisplaySize;
  ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.80f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
  ImGui::SetNextWindowBgAlpha(0.6f);
  ImGui::Begin("##swapnote", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
               ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
  ImGui::SetWindowFontScale(std::max(1.0f, ds.y / 480.0f));
  ImGui::TextUnformatted(note.c_str());
  ImGui::End();
}

// ---- the faces under the HUD's name bars
namespace {
rex::ui::ImmediateDrawer* g_drawer = nullptr;
int g_faces_mode = 1;            // 0 off, 1 while swapping, 2 always
uint64_t g_peek_at = 0;          // Share last held (UI thread)
struct FaceRow {
  int hud = -1;
  std::string face[3];   // previous, playing, next
  bool selected = false;
};
std::vector<FaceRow> g_rows;     // the last copy taken (the worker can hold g_lock a while)
uint64_t g_rows_note_at = 0;
// UI thread only; never freed (the drawer may be gone by the time statics are)
auto* g_face_tex = new std::map<std::string, std::unique_ptr<rex::ui::ImmediateTexture>>();
}  // namespace

void NbaPlayerSwapSetDrawer(rex::ui::ImmediateDrawer* drawer) { g_drawer = drawer; }
void NbaPlayerSwapPeek() { g_peek_at = NbaNowMs(); }

void NbaPlayerSwapSettings(bool save) {
  NbaSettingI(save, "swap.faces", g_faces_mode);
  {
    bool u = g_uniforms.load();
    NbaSettingB(save, "swap.uniforms", u);
    if (!save) g_uniforms = u;
  }
  for (int side = 0; side < 2; ++side) {
    int pool = g_pool_team[side].load();
    NbaSettingI(save, side ? "swap.pool_team.right" : "swap.pool_team.left", pool);
    if (!save) g_pool_team[side] = pool;
  }
  if (!save) g_faces_mode = std::clamp(g_faces_mode, 0, 2);
}

void NbaPlayerSwapFaces() {
  if (!g_drawer || g_faces_mode == 0) return;
  {
    std::unique_lock<std::mutex> g(g_lock, std::try_to_lock);
    if (g.owns_lock()) {
      g_rows.clear();
      g_rows_note_at = g_note_at;
      for (size_t i = 0; i < g_slots.size(); ++i) {
        const Slot& s = g_slots[i];
        if (s.stat_id < 0 || s.stat_id > 3) continue;
        FaceRow r;
        r.hud = s.stat_id;
        r.selected = int(i) == g_selected;
        const int who[3] = {s.peek_prev, s.shown, s.peek_next};
        for (int k = 0; k < 3; ++k) {
          if (who[k] < 0 || (k != 1 && who[k] == s.shown)) continue;
          r.face[k] = TexOf(g_index[size_t(who[k])], s.pack, kHead);
          if (g_face_tex->count(r.face[k])) continue;
          auto it = g_portraits.find(r.face[k]);
          if (it != g_portraits.end() && !it->second.empty())
            (*g_face_tex)[r.face[k]] = g_drawer->CreateTexture(
                kPortrait, kPortrait, rex::ui::ImmediateTextureFilter::kLinear, false, it->second.data());
        }
        g_rows.push_back(r);
      }
    }
  }
  const uint64_t now = NbaNowMs();
  const bool peeking = now - g_peek_at < 3000 || now - g_rows_note_at < 3000;
  if (g_faces_mode == 1 && !peeking) return;
  // the game's picture: 16:9, letterboxed in the window
  const ImVec2 ds = ImGui::GetIO().DisplaySize;
  float gw = ds.x, gh = ds.y, gx = 0, gy = 0;
  if (gw / gh > 16.0f / 9.0f) {
    gw = gh * 16.0f / 9.0f;
    gx = (ds.x - gw) / 2;
  } else {
    gh = gw * 9.0f / 16.0f;
    gy = (ds.y - gh) / 2;
  }
  static const float kBarX[4] = {0.138f, 0.300f, 0.680f, 0.833f};   // name / turbo bar centres
  ImDrawList* dl = ImGui::GetBackgroundDrawList();
  const float big = gh * 0.085f, side_size = big * 0.66f, top = gy + gh * 0.205f, gap = big * 0.06f;
  auto draw = [&](const std::string& face, float x, float y, float size, float alpha, bool ring) {
    const ImVec2 a(x, y), b(x + size, y + size);
    dl->AddRectFilled(a, b, IM_COL32(12, 14, 20, int(215 * alpha)), size * 0.2f);
    auto it = g_face_tex->find(face);
    if (it != g_face_tex->end() && it->second)
      dl->AddImage(reinterpret_cast<ImTextureID>(it->second.get()), a, b, ImVec2(0, 0), ImVec2(1, 1),
                   IM_COL32(255, 255, 255, int(255 * alpha)));
    if (ring)
      dl->AddRect(a, b, IM_COL32(255, 200, 40, 235), size * 0.2f, 0, std::max(2.0f, size * 0.05f));
    else
      dl->AddRect(a, b, IM_COL32(255, 255, 255, int(90 * alpha)), size * 0.2f, 0, 1.0f);
  };
  for (const FaceRow& r : g_rows) {
    const float cx = gx + gw * kBarX[r.hud];
    if (!r.face[0].empty()) draw(r.face[0], cx - big / 2 - gap - side_size, top + (big - side_size) / 2, side_size, 0.6f, false);
    if (!r.face[1].empty()) draw(r.face[1], cx - big / 2, top, big, 1.0f, peeking && r.selected);
    if (!r.face[2].empty()) draw(r.face[2], cx + big / 2 + gap, top + (big - side_size) / 2, side_size, 0.6f, false);
  }
}

void NbaPlayerSwapFacesUi() {
  ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled)); ImGui::TextWrapped("%s", "Pad, holding RB: d-pad up / down next / previous player, right / left pick who"); ImGui::PopStyleColor();
  {   // where the players swapped in come from
    std::unique_lock<std::mutex> g(g_lock, std::try_to_lock);
    static std::vector<std::pair<int, std::string>> teams;   // id, label (rebuilt with the index)
    static size_t built_for = 0;
    if (g.owns_lock() && built_for != g_index.size()) {
      built_for = g_index.size();
      teams.clear();
      std::map<int, std::vector<std::string>> by_team;
      for (const Player& p : g_index)
        if (p.team != 99) by_team[p.team].push_back(p.last.empty() ? p.first : p.last);
      for (const auto& [id, names] : by_team) {
        if (names.size() < 2) continue;
        std::string label = "Team " + std::to_string(id) + ":";
        for (size_t i = 0; i < names.size() && i < 4; ++i) label += (i ? ", " : " ") + names[i];
        if (names.size() > 4) label += " (" + std::to_string(names.size()) + ")";
        teams.emplace_back(id, label);
      }
    }
    // who's on each side now, to tell the two apart
    std::string who[2];
    if (g.owns_lock())
      for (const Slot& sl : g_slots) {
        const int side = SideOf(sl);
        if (side < 0) continue;
        const Player& o = g_index[size_t(sl.original)];
        who[side] += (who[side].empty() ? "" : ", ") + (o.last.empty() ? o.first : o.last);
      }
    static std::string who_kept[2];
    for (int side = 0; side < 2; ++side)
      if (!who[side].empty()) who_kept[side] = who[side];
    ImGui::TextUnformatted("Swap in from:");
    for (int side = 0; side < 2; ++side) {
      ImGui::PushID(side);
      const int pool = g_pool_team[side].load();
      std::string now = "their own team";
      for (const auto& [id, label] : teams)
        if (id == pool) now = label;
      const std::string side_label = std::string(side ? "Right team" : "Left team") +
                                     (who_kept[side].empty() ? "" : " (" + who_kept[side] + ")");
      ImGui::TextUnformatted(side_label.c_str());
      ImGui::SameLine();
      ImGui::SetNextItemWidth(-1);
      const char* key = side ? "swap.pool_team.right" : "swap.pool_team.left";
      if (ImGui::BeginCombo("##pool", now.c_str())) {
        if (ImGui::Selectable("their own team", pool < 0)) {
          g_pool_team[side] = -1;
          int v = -1;
          NbaSettingI(true, key, v);
        }
        for (const auto& [id, label] : teams)
          if (ImGui::Selectable(label.c_str(), id == pool)) {
            g_pool_team[side] = id;
            int v = id;
            NbaSettingI(true, key, v);
          }
        ImGui::EndCombo();
      }
      ImGui::PopID();
    }
  }
  {
    bool u = g_uniforms.load();
    if (ImGui::Checkbox("Uniform follows the player (his teammate's changes too)", &u)) {
      g_uniforms = u;
      NbaSettingB(true, "swap.uniforms", u);
    }
  }
  ImGui::TextUnformatted("Faces under names");
  ImGui::SameLine();
  const char* const names[3] = {"Off", "While swapping", "Always"};
  ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9);
  if (ImGui::Combo("##faces", &g_faces_mode, names, 3)) NbaSettingI(true, "swap.faces", g_faces_mode);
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
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled)); ImGui::TextWrapped("%s", "Face, body, shoes, HUD name, number, ratings, height, moves and announcer call."); ImGui::PopStyleColor();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled)); ImGui::TextWrapped("%s", "(Shoes and builds stay when a teammate on court has the same ones.)"); ImGui::PopStyleColor();
  }
}

// ---- the PLAYER page's STATS: each player on court's ratings and height, live
namespace {
constexpr const char* kRatingNames[10] = {"Speed", "3-pointers", "2-pointers", "Dunks", "Passing",
                                          "Dribbling", "Steals", "Blocks", "Strength", "Clutch"};
}

std::string NbaPlayerSwapNameOf(int stat_id) {
  static std::string kept[8];
  if (stat_id < 0 || stat_id >= 8) return "";
  std::unique_lock<std::mutex> g(g_lock, std::try_to_lock);
  if (g.owns_lock()) {
    kept[stat_id].clear();
    for (const Slot& sl : g_slots)
      if (sl.stat_id == stat_id) kept[stat_id] = g_index[size_t(sl.shown)].Label();
  }
  return kept[stat_id];
}

void NbaPlayerStatsUi() {
  Start();
  struct Row {
    int id;
    std::string label;
    std::vector<int> own;   // the player's own ratings (index), for "his own"
    float own_height;
  };
  std::vector<Row> rows;
  {
    std::unique_lock<std::mutex> g(g_lock, std::try_to_lock);
    static std::vector<Row> kept;
    if (g.owns_lock()) {
      kept.clear();
      for (const Slot& sl : g_slots) {
        if (sl.stat_id < 0) continue;
        const Player& p = g_index[size_t(sl.shown)];
        kept.push_back({sl.stat_id, p.Label(), p.ratings, p.height});
      }
      std::stable_sort(kept.begin(), kept.end(), [](const Row& a, const Row& b) { return a.id < b.id; });
      // one row per match slot: the index can hold a player twice (two spellings, e.g. Dwyane /
      // Dwayne Wade), and both entries then find the same slot on court
      kept.erase(std::unique(kept.begin(), kept.end(), [](const Row& a, const Row& b) { return a.id == b.id; }),
                 kept.end());
    }
    rows = kept;
  }
  if (rows.empty()) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled)); ImGui::TextWrapped("%s", "Start a match: each player's ratings show here, to change while playing."); ImGui::PopStyleColor();
    return;
  }
  for (const Row& r : rows) {
    ImGui::PushID(r.id);
    float now[10];
    if (!NbaStatRatings(r.id, now)) {
      ImGui::PopID();
      continue;
    }
    const std::string head = r.label + "##stats";
    if (ImGui::CollapsingHeader(head.c_str())) {
      bool changed = false;
      for (int k = 0; k < 10; ++k) {
        int v = int(std::lround(now[k] * 10.0f));
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12);
        if (ImGui::SliderInt(kRatingNames[k], &v, 1, 10)) {
          now[k] = float(v) / 10.0f;
          changed = true;
        }
      }
      if (changed) NbaStatSetRatings(r.id, now);
      float h = 0;
      if (NbaStatHeight(r.id, &h)) {
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12);
        if (ImGui::SliderFloat("Height (scale)", &h, 0.6f, 1.4f, "%.2f")) NbaStatSetHeight(r.id, h);
      }
      if (r.own.size() == 10 && ImGui::Button("His own values")) {
        float own[10];
        for (int k = 0; k < 10; ++k) own[k] = float(r.own[size_t(k)]) / 10.0f;
        NbaStatSetRatings(r.id, own);
        if (r.own_height > 0) NbaStatSetHeight(r.id, r.own_height);
      }
    }
    ImGui::PopID();
  }
  ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled)); ImGui::TextWrapped("%s", "Ratings 1-10 as in the editor; they last until the match ends (or a swap)."); ImGui::PopStyleColor();
}

namespace {
std::string Squashed(const std::string& s) {   // "Lebron James", "lebron_james" -> "lebronjames"
  std::string o;
  for (const char c : s)
    if (std::isalnum(static_cast<unsigned char>(c))) o += char(std::tolower(static_cast<unsigned char>(c)));
  return o;
}

// Edits between two names (a swap of neighbours counts as one: "dwyane" / "dwayne")
int NameDistance(const std::string& a, const std::string& b) {
  const size_t n = a.size(), m = b.size();
  std::vector<std::vector<int>> d(n + 1, std::vector<int>(m + 1));
  for (size_t i = 0; i <= n; ++i) d[i][0] = int(i);
  for (size_t j = 0; j <= m; ++j) d[0][j] = int(j);
  for (size_t i = 1; i <= n; ++i)
    for (size_t j = 1; j <= m; ++j) {
      d[i][j] = std::min({d[i - 1][j] + 1, d[i][j - 1] + 1, d[i - 1][j - 1] + (a[i - 1] != b[j - 1])});
      if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1]) d[i][j] = std::min(d[i][j], d[i - 2][j - 2] + 1);
    }
  return d[n][m];
}

// The slot of a player by the game's name for him (g_lock held). The game's record names and the
// index's don't always agree ("paul_gasol" for Pau Gasol, "dwayne_wade" for Dwyane Wade): the
// exact name first, else the one nearest by a couple of letters, if no other is as near.
const Slot* SlotNamed(const std::string& who, bool shown) {
  const std::string want = Squashed(who);
  if (want.empty()) return nullptr;
  const Slot* best = nullptr;
  int best_d = 3;
  bool tie = false;
  for (const Slot& s : g_slots) {
    if (s.original < 0 || (shown && s.shown < 0)) continue;
    const Player& o = g_index[size_t(s.original)];
    const std::string key = Squashed(o.key), label = Squashed(o.Label());
    if (key == want || label == want) return &s;
    const int d = std::min(NameDistance(key, want), NameDistance(label, want));
    if (d < best_d) { best_d = d; best = &s; tie = false; }
    else if (d == best_d && best && best->original != s.original) tie = true;
  }
  return tie ? nullptr : best;
}
}  // namespace

int NbaPlayerSwapStatIdOf(const std::string& who) {
  std::unique_lock<std::mutex> g(g_lock, std::try_to_lock);
  if (!g.owns_lock() || !g_ready) return -2;
  const Slot* s = SlotNamed(who, false);
  return s ? s->stat_id : -1;
}

bool NbaPlayerSwapKitOf(const std::string& who, NbaPlayerKit* out) {
  std::unique_lock<std::mutex> g(g_lock, std::try_to_lock);
  if (!g.owns_lock() || !g_ready) return false;
  if (const Slot* found = SlotNamed(who, true)) {
    const Slot& s = *found;
    const Player& p = g_index[size_t(s.shown)];
    // the uniform for his side (packs: away, home) when the match says - the face, which found
    // him, is the same in both
    int pack = s.pack;
    const int home = s.stat_id >= 0 ? NbaJerseyHomeOf(s.stat_id) : -1;
    if (home >= 0 && p.packs.size() > 1) pack = home ? 1 : 0;
    out->face = TexOf(p, pack, kHead);
    out->body = TexOf(p, pack, kBody);
    out->shoes = TexOf(p, pack, kShoes);
    // the kit is the match team's (as loaded), not the one in his own pack
    out->jersey = !s.kit_own.empty() ? s.kit_own : TexOf(p, pack, kJersey);
    out->build = p.model;
    return true;
  }
  return false;
}

bool NbaPlayerSwapBodyAt(const std::string& who, uint32_t physical) {
  std::unique_lock<std::mutex> g(g_lock, std::try_to_lock);
  if (!g.owns_lock() || !g_ready) return false;
  if (const Slot* found = SlotNamed(who, false)) {
    const Slot& s = *found;
    if (s.tex[kBody] < 0 || size_t(s.tex[kBody]) >= g_loaded.size()) return false;
    const Loaded& l = g_loaded[size_t(s.tex[kBody])];
    const uint32_t at = l.at & 0x1FFFFFFFu;   // the 0xA0000000 view of physical memory
    return physical >= at && physical < at + std::max<uint32_t>(l.layout.length, 0x1000);
  }
  return false;
}

std::vector<uint8_t> NbaPlayerSwapPicture(const std::string& name, int* w, int* h) {
  std::unique_lock<std::mutex> g(g_lock, std::try_to_lock);
  if (!g.owns_lock() || !g_ready || name.empty()) return {};
  return Picture(g_players_ast.Read(name), w, h);
}
