// NBA JAM: On Fire Edition - Video and Match tabs in the game's own Settings screen
//
// (Match, tab 9, works exactly as Video does below; its rows are src/match_settings.cpp.)
//
// Options > Settings is one screen with a row of tabs - Gameplay, Privileges
// and Audio from the main menu - and it holds no settings of its own. It asks
// the game's settings object (the Bounce_Settings natives, registered in
// sub_828A8E90) for everything: which tabs to show, the rows in each, the
// choices on each row, which choice is current, and to change one. This adds
// a fourth tab by answering those questions for it, so the rows, arrows,
// sounds and Restore Defaults are the screen's own and only the answers are
// the port's. The settings themselves are in src/video_settings.cpp.
//
// Tabs are numbered 0-7 in the game. The Video tab is 8, which nothing in the
// game knows about:
//
//   - The tab list (sub_822D7688) builds the numbers for where the screen was
//     opened from, then gives each a name from a table of eight. Wherever the
//     list has Audio (4) in it among others, 8 goes on the end; its name and
//     the line under the tabs are supplied, and the table is not read past
//     its end.
//   - A tab's rows (sub_822E2308) are counted first (sub_822DC750, which
//     says none for a tab it does not know, and is given the row count) and then built
//     by a switch with no case for 8. At the switch's common exit, tab 8 gets
//     its rows, built through the same calls the game's own builders make: an
//     `id`, a `control` of 0 (a list of choices), a `name`, and `canedit`.
//   - Choices (sub_822DCC58), the current choice (sub_822DD800), a change
//     (sub_822DD980) and Restore Defaults (sub_822DD628) are each taken over
//     at their first instruction for the Video rows' ids and Video's tab
//     number, and left alone for everything else.
//
// The rows are ids 0x7100 and up. The game reads ids below 15 as its own
// settings, 15-999 as Privileges and 1000 up as profile settings, which is
// why each of those methods is caught before it looks.
//
// Answering means calling the game: the screen's result objects are the
// game's, filled through their own virtual methods. A mid-ASM hook is handed
// references into the guest's register file, and r3 is the first thing in
// PPCContext, so the context is reached through it; the guest functions are
// then called through the module's dispatch table, as an indirect call in
// recompiled code would be. Text the game is given has to be in guest memory,
// so each string is copied into the guest heap once and reused.

#include "video_tab.h"

#include <cstring>
#include <set>
#include <string>
#include <mutex>
#include <string>
#include <unordered_map>

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "guest_base.h"
#include "match_settings.h"
#include "video_settings.h"

namespace {

constexpr uint32_t kVideoTab = 8;
constexpr uint32_t kMatchTab = 9;   // the F10 panel's match options (src/match_settings.cpp)
constexpr uint32_t kMatchFirstId = 0x7200;
constexpr uint32_t kAudioTab = 4;
constexpr uint32_t kPrivilegesTab = 1;
constexpr uint32_t kFirstId = 0x7100;

// The module's layout, as generated/default/nbajam_ofe_pch.h has it: the
// dispatch table sits after the image, one host pointer per guest
// instruction slot.
constexpr uint64_t kImageBase = 0x82000000ull;
constexpr uint64_t kImageSize = 0xC50000ull;
constexpr uint64_t kCodeBase = 0x82200000ull;

// The tab names, indexed by tab number. Entry 4 is Audio's; Video borrows
// it for the lookup and then has its own name put in place of the result.
constexpr uint32_t kTabNameKeys = 0x82B2BAD0;

uint8_t* Base() { return reinterpret_cast<uint8_t*>(NbaGuestBase()); }

uint32_t Load32(uint32_t at) {
  uint32_t v;
  std::memcpy(&v, Base() + at, 4);
  return __builtin_bswap32(v);
}

PPCContext& Context(PPCRegister& r3) {
  return *reinterpret_cast<PPCContext*>(&r3);
}

// Call a guest function with up to four integer arguments; returns r3.
uint32_t Call(PPCContext& ctx, uint32_t fn, uint64_t a, uint64_t b = 0,
              uint64_t c = 0, uint64_t d = 0) {
  uint8_t* base = Base();
  PPCFunc* f = *reinterpret_cast<PPCFunc**>(
      base + kImageBase + kImageSize + (uint64_t(fn) - kCodeBase) * 2);
  if (!f) {
    REXLOG_ERROR("video tab: no function at {:08X}", fn);
    return 0;
  }
  ctx.r3.u64 = a;
  ctx.r4.u64 = b;
  ctx.r5.u64 = c;
  ctx.r6.u64 = d;
  f(ctx, base);
  return ctx.r3.u32;
}

// A virtual call on a guest object: `slot` is the byte offset in its vtable.
uint32_t Virtual(PPCContext& ctx, uint32_t obj, uint32_t slot, uint64_t b = 0,
                 uint64_t c = 0, uint64_t d = 0) {
  return Call(ctx, Load32(Load32(obj) + slot), obj, b, c, d);
}

// A string the game can read, made once and kept.
uint32_t Text(const std::string& s) {
  static std::mutex lock;
  static std::unordered_map<std::string, uint32_t> made;
  std::lock_guard<std::mutex> guard(lock);
  auto it = made.find(s);
  if (it != made.end()) return it->second;
  auto* kernel = rex::system::kernel_state();
  if (!kernel || !kernel->memory()) return 0;
  const uint32_t at = kernel->memory()->SystemHeapAlloc(uint32_t(s.size() + 1));
  if (!at) return 0;
  std::memcpy(Base() + at, s.c_str(), s.size() + 1);
  made.emplace(s, at);
  return at;
}

// The result objects' methods, as the game's builders use them.
constexpr uint32_t kSetCount = 4;   // (count) on a list of choices
constexpr uint32_t kSetBool = 8;    // (row, key, value) on rows
constexpr uint32_t kSetText = 8;    // (index, text) on a list of choices
constexpr uint32_t kSetInt = 12;    // (row, key, value) on rows; (value) on a single value
constexpr uint32_t kGetInt = 12;    // () on the value a change arrives with
constexpr uint32_t kSetString = 20; // (row, key, text) on rows

bool IsVideoRow(uint32_t id) {
  return id >= kFirstId && id < kFirstId + NbaVideoRows().size();
}

bool IsMatchRow(uint32_t id) {
  return id >= kMatchFirstId && id < kMatchFirstId + NbaMatchRowCount();
}

bool OurTab(uint32_t tab) { return tab == kVideoTab || tab == kMatchTab; }

// A row of either tab, by id.
struct AnyRow {
  std::string name;
  std::vector<std::string> choices;
  int at = 0;
};

AnyRow RowOf(uint32_t id) {
  if (IsMatchRow(id)) {
    const NbaMatchRow m = NbaMatchRows()[id - kMatchFirstId];
    return {m.name, m.choices, m.at};
  }
  const NbaVideoRow v = NbaVideoRows()[id - kFirstId];
  return {v.name, v.choices, v.at};
}

}  // namespace

void NbaVideoTabList(PPCRegister& r1, PPCRegister& r25) {
  const uint32_t list = r1.u32 + 96;
  const uint32_t n = r25.u32;
  // In a match (the pause menu's Options > Settings) the list is Audio alone; from the main menu
  // Gameplay, Privileges and Audio. Either way Video and Match go on the end. Before a match:
  // 7 and 1 (see below).
  if (n < 1 || n > 3) return;
  {   // which tabs each screen asks for, once each (the pre-match screen's differ)
    static std::set<std::string> seen;
    std::string s;
    for (uint32_t i = 0; i < n; ++i) s += std::to_string(Load32(list + 4 * i)) + " ";
    if (seen.insert(s).second) REXLOG_INFO("settings tabs: {}", s);
  }
  bool audio = false;
  for (uint32_t i = 0; i < n; ++i) {
    audio = audio || Load32(list + 4 * i) == kAudioTab;
  }
  const uint32_t v = __builtin_bswap32(kVideoTab), m = __builtin_bswap32(kMatchTab);
  if (!audio) {
    // The screen before a match (after the teams are chosen) asks for its Gameplay tab (7) and
    // Privileges (1): Match goes on the end there too (Video has no business there).
    bool privileges = false;
    for (uint32_t i = 0; i < n; ++i) privileges = privileges || Load32(list + 4 * i) == kPrivilegesTab;
    if (!privileges) return;
    std::memcpy(Base() + list + 4 * n, &m, 4);
    r25.u64 = n + 1;
    return;
  }
  // two more on the end (the list has room: the function's frame keeps 96-167 free)
  std::memcpy(Base() + list + 4 * n, &v, 4);
  std::memcpy(Base() + list + 4 * (n + 1), &m, 4);
  r25.u64 = n + 2;
}

void NbaVideoTabNameKey(PPCRegister& r5, PPCRegister& r28) {
  if (OurTab(r28.u32)) r5.u64 = Load32(kTabNameKeys + 4 * kAudioTab);
}

void NbaVideoTabName(PPCRegister& r6, PPCRegister& r28) {
  if (r28.u32 == kVideoTab) r6.u64 = Text("VIDEO");
  if (r28.u32 == kMatchTab) r6.u64 = Text("MATCH");
}

void NbaVideoTabMessage(PPCRegister& r6, PPCRegister& r28) {
  if (r28.u32 == kVideoTab) {
    r6.u64 = Text("Output resolution, render scale and refresh rate apply after restart.");
  }
  if (r28.u32 == kMatchTab) {
    r6.u64 = Text("Match options (more on F10). Rim height: after a restart.");
  }
}

void NbaVideoTabNoDescription(PPCRegister& r27, PPCRegister& r28) {
  if (OurTab(r28.u32)) r27.u64 = 0;
}

void NbaVideoTabRows(PPCRegister& r3, PPCRegister& r29, PPCRegister& r31) {
  if (!OurTab(r29.u32)) return;
  PPCContext& ctx = Context(r3);
  const uint32_t out = r31.u32;
  const bool match = r29.u32 == kMatchTab;
  std::vector<std::string> names;
  if (match) {
    for (const auto& m : NbaMatchRows()) names.push_back(m.name);
  } else {
    for (const auto& v : NbaVideoRows()) names.push_back(v.name);
  }
  const uint32_t first = match ? kMatchFirstId : kFirstId;
  for (uint32_t i = 0; i < names.size(); ++i) {
    Virtual(ctx, out, kSetInt, i, Text("id"), first + i);
    Virtual(ctx, out, kSetInt, i, Text("control"), 0);
    Virtual(ctx, out, kSetString, i, Text("name"), Text(names[i]));
    Virtual(ctx, out, kSetBool, i, Text("canedit"), 1);
  }
}

bool NbaVideoTabRowCount(PPCRegister& r3, PPCRegister& r4) {
  if (!OurTab(r4.u32)) return false;
  r3.u64 = r4.u32 == kMatchTab ? NbaMatchRowCount() : NbaVideoRows().size();
  return true;
}

bool NbaVideoTabChoices(PPCRegister& r3, PPCRegister& r4, PPCRegister& r6) {
  if (!IsVideoRow(r4.u32) && !IsMatchRow(r4.u32)) return false;
  PPCContext& ctx = Context(r3);
  const uint32_t out = r6.u32;
  const AnyRow row = RowOf(r4.u32);
  Virtual(ctx, out, kSetCount, row.choices.size());
  for (uint32_t i = 0; i < row.choices.size(); ++i) {
    Virtual(ctx, out, kSetText, i, Text(row.choices[i]));
  }
  return true;
}

bool NbaVideoTabValue(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5) {
  if (!IsVideoRow(r4.u32) && !IsMatchRow(r4.u32)) return false;
  PPCContext& ctx = Context(r3);
  const uint32_t out = r5.u32;
  Virtual(ctx, out, kSetInt, uint32_t(RowOf(r4.u32).at));
  return true;
}

bool NbaVideoTabChange(PPCRegister& r3, PPCRegister& r4, PPCRegister& r6) {
  // r4 is the guest's register: the call below can change it, so the row is read first.
  const uint32_t id = r4.u32;
  if (!IsVideoRow(id) && !IsMatchRow(id)) return false;
  PPCContext& ctx = Context(r3);
  const int at = int(Virtual(ctx, r6.u32, kGetInt));
  if (IsMatchRow(id)) {
    NbaMatchSet(int(id - kMatchFirstId), at);
  } else {
    NbaVideoSet(int(id - kFirstId), at);
  }
  return true;
}

bool NbaVideoTabReset(PPCRegister& r4) {
  if (!OurTab(r4.u32)) return false;
  if (r4.u32 == kMatchTab) NbaMatchReset(); else NbaVideoReset();
  return true;
}
