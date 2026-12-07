// NBA JAM: On Fire Edition - choosing between versions of the game's sound, live.
//
// The announcer: nbajam-ofe-tools/editor/announcer.py puts other recordings (the classic
// arcade calls, say) in by appending them to the commentary bank (samples.sbs) and pointing
// lines at them in its index (samples.sbr), keeping the stock files as *.original. The bank
// then holds both sets, and the only difference between "classic" and "stock" is the index.
// The game keeps the whole index in memory for as long as it runs (found at the same place in
// menus and in a match), so switching is writing the other version's bytes over it - no
// reload, the next line spoken uses the new choice.
//
// Built as a list of packs so other sounds can join later: each one a file the game holds in
// memory, with its versions on disk; the choice is kept in live_tweaks.ini.

#include "sound_packs.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/flags.h>

#include "guest_base.h"
#include "host.h"
#include "settings.h"

namespace {

struct Version {
  std::string label;
  std::vector<uint8_t> bytes;
};

struct Pack {
  const char* key;        // in live_tweaks.ini: sound.<key>
  const char* label;      // on the panel
  const char* rel;        // the file, under the game folder
  std::vector<Version> versions;   // [0] what is installed, [1] the stock one (when it differs)
  int want = 0;           // chosen version
  int shown = -1;         // the version known to be in memory (-1: not checked)
  uint32_t at = 0;        // where the game holds it (guest address), 0 = not found yet
  bool loaded = false;
  size_t lo = 0, hi = 0;  // the stretch where the versions differ (the game writes its own
                          // things into the header - the file's path - so only this is compared)
};

std::mutex g_lock;
std::vector<Pack> g_packs = {
    {"announcer", "Announcer", "data/xenon/audio/speech/samples/commentary/eng/samples.sbr", {}, 0, -1, 0, false},
};
std::atomic<bool> g_started{false};

uint8_t* Base() { return reinterpret_cast<uint8_t*>(NbaGuestBase()); }

std::vector<uint8_t> ReadAll(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary);
  if (!in) return {};
  return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), {});
}

// The game folder, and the base game's when a mod is running without its own copy.
std::vector<std::filesystem::path> Roots() {
  std::vector<std::filesystem::path> out;
  const std::string root = REXCVAR_GET(game_data_root);
  if (root.empty()) return out;
  std::filesystem::path r(root);
  out.push_back(r);
  if (r.parent_path().filename() == "mods") out.push_back(r.parent_path().parent_path());
  return out;
}

void LoadVersions(Pack& p) {   // g_lock
  p.loaded = true;
  for (const auto& root : Roots()) {
    const auto file = root / p.rel;
    std::error_code ec;
    if (!std::filesystem::exists(file, ec)) continue;
    auto now = ReadAll(file);
    auto stock = ReadAll(file.string() + ".original");
    if (now.empty()) return;
    if (!stock.empty() && stock.size() == now.size() && stock != now) {
      p.versions.push_back({"Classic", std::move(now)});
      p.versions.push_back({"Original", std::move(stock)});
    } else {
      p.versions.push_back({"Original", std::move(now)});
    }
    if (p.versions.size() >= 2) {
      const auto& a = p.versions[0].bytes;
      const auto& b = p.versions[1].bytes;
      size_t lo = 0, hi = a.size();
      while (lo < hi && a[lo] == b[lo]) ++lo;
      while (hi > lo && a[hi - 1] == b[hi - 1]) --hi;
      p.lo = lo;
      p.hi = hi;
    }
    REXLOG_INFO("sound: {} - {} version(s) from {} (they differ in 0x{:X}-0x{:X})", p.label, p.versions.size(),
                file.string(), p.lo, p.hi);
    return;
  }
}

// Every readable stretch of guest memory below the mirrors.
template <class F>
void EachRegion(F&& f) {
  uint8_t* base = Base();
  uint64_t a = 0x40000000ull;
  while (a < 0xC0000000ull) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(base + a, &mbi, sizeof(mbi))) break;
    const uint64_t start = uint64_t(reinterpret_cast<uint8_t*>(mbi.BaseAddress) - base);
    const uint64_t end = start + mbi.RegionSize;
    const DWORD prot = mbi.Protect & 0xFF;
    if (mbi.State == MEM_COMMIT && !(mbi.Protect & PAGE_GUARD) &&
        (prot == PAGE_READWRITE || prot == PAGE_READONLY || prot == PAGE_EXECUTE_READWRITE ||
         prot == PAGE_EXECUTE_READ || prot == PAGE_WRITECOPY))
      if (!f(start < a ? a : start, end)) return;
    a = end > a ? end : a + 0x1000;
  }
}

// Which version is in memory at `at`, or -1.
// The game maps and frees memory as it loads, so a region seen a moment ago can be gone by the
// time it is read. ReadProcessMemory on ourselves says so instead of faulting (this project is
// built without asynchronous exceptions, so __try would not catch it).
bool Copy(uint64_t at, void* out, size_t n) {
  SIZE_T got = 0;
  return ReadProcessMemory(GetCurrentProcess(), Base() + at, out, n, &got) && got == n;
}

int Which(const Pack& p, uint32_t at) {
  std::vector<uint8_t> m(p.hi - p.lo);
  if (!Copy(uint64_t(at) + p.lo, m.data(), m.size())) return -1;
  for (size_t v = 0; v < p.versions.size(); ++v)
    if (std::memcmp(m.data(), p.versions[v].bytes.data() + p.lo, m.size()) == 0) return int(v);
  return -1;
}

// Look for the file in guest memory: its first 48 bytes (the game writes the file's path in
// after those), then the stretch the versions differ in.
uint32_t Find(const Pack& p) {
  const auto& first = p.versions[0].bytes;
  if (first.size() < 64) return 0;
  uint32_t found = 0;
  constexpr uint64_t kChunk = 1 << 20;
  std::vector<uint8_t> buf(kChunk + 48);
  EachRegion([&](uint64_t start, uint64_t end) {
    for (uint64_t c = start; c + first.size() <= end; c += kChunk) {
      const uint64_t n = std::min<uint64_t>(kChunk + 48, end - c);   // + 48: a match across chunks
      if (!Copy(c, buf.data(), size_t(n))) continue;                  // gone meanwhile: skip it
      for (uint64_t a = c; a < c + kChunk && a + first.size() <= end; a += 4) {
        const uint8_t* m = buf.data() + (a - c);
        if (m[0] != first[0] || std::memcmp(m, first.data(), 48) != 0) continue;
        if (Which(p, uint32_t(a)) >= 0) { found = uint32_t(a); return false; }
      }
    }
    return true;
  });
  return found;
}

void Apply(Pack& p) {   // g_lock
  if (!p.at || p.want < 0 || p.want >= int(p.versions.size())) return;
  const int now = Which(p, p.at);
  if (now < 0) { p.at = 0; p.shown = -1; return; }   // moved or gone: look again
  if (now != p.want) {
    const auto& want = p.versions[size_t(p.want)].bytes;
    const auto& have = p.versions[size_t(now)].bytes;
    // only the bytes that differ, so nothing else the game holds there is touched
    for (size_t i = p.lo; i < p.hi; ++i)
      if (want[i] != have[i])
        WriteProcessMemory(GetCurrentProcess(), Base() + p.at + i, &want[i], 1, nullptr);
    REXLOG_INFO("sound: {} -> {}", p.label, p.versions[size_t(p.want)].label);
  }
  p.shown = p.want;
}

void Worker() {
  for (;;) {
    {
      std::unique_lock<std::mutex> g(g_lock);
      for (Pack& p : g_packs) {
        if (!p.loaded) LoadVersions(p);
        if (p.versions.size() < 2) continue;
        if (!p.at) {
          g.unlock();
          const uint32_t at = Find(p);   // slow: not under the lock
          g.lock();
          if (at) {
            p.at = at;
            REXLOG_INFO("sound: {} in memory at 0x{:08X} ({})", p.label, at,
                        p.versions[size_t(Which(p, at))].label);
          }
        }
        Apply(p);
      }
    }
    std::this_thread::sleep_for(std::chrono::seconds(2));
  }
}

}  // namespace

void NbaSoundStart() {
  if (g_started.exchange(true)) return;
  std::thread(Worker).detach();
}

void NbaSoundUi() {
  NbaSoundStart();
  std::lock_guard<std::mutex> g(g_lock);
  bool any = false;
  for (Pack& p : g_packs) {
    if (p.versions.size() < 2) continue;
    any = true;
    const char* items[4];
    int n = 0;
    for (const Version& v : p.versions) if (n < 4) items[n++] = v.label.c_str();
    ImGui::SetNextItemWidth(-1);
    ImGui::Combo((std::string("##") + p.key).c_str(), &p.want, items, n);
    ImGui::TextDisabled(p.at ? "%s: %s" : "%s: %s (waiting for the game to load it)", p.label,
                        p.versions[size_t(p.want)].label.c_str());
  }
  if (!any) ImGui::TextDisabled("No other announcer installed (editor: Announcer).");
}

void NbaSoundSet(int pack, int version) {
  std::lock_guard<std::mutex> g(g_lock);
  if (pack >= 0 && pack < int(g_packs.size()) && version >= 0 && version < int(g_packs[size_t(pack)].versions.size()))
    g_packs[size_t(pack)].want = version;
}

void NbaSoundSettings(bool save) {
  std::lock_guard<std::mutex> g(g_lock);
  for (Pack& p : g_packs) {
    if (!p.loaded) LoadVersions(p);
    std::string key = std::string("sound.") + p.key;
    int v = p.want;
    NbaSettingI(save, key, v);
    if (!save && v >= 0 && v < int(p.versions.size())) p.want = v;
  }
}
