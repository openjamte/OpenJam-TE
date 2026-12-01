// NBA JAM: On Fire Edition - changing songs from the overlay and the pad.
//
// The game's music is EA's Pathfinder engine; songs are chosen by a track controller (the
// global at 0x82BA154C) that keeps each playlist as a list of song ids (20-byte entries at
// controller+8: begin, end, ..., current position at +16; the playing list's number at +24).
// The Jam Trax screen's PlayNextTrack is sub_822CCBD8(controller, 1): stop, step the position
// one on (wrapping), play that id with sub_822CC318(controller, id). Previous does the same
// stepping back, with the game's own stop (sub_822CC288) and play.
//
// Those are guest functions, so they're called on a game thread: the pad hook
// (src/scripted_input.cpp) pumps whatever was asked for, reaching the guest context through
// its r3 the way src/video_tab.cpp does, and puts every register back afterwards.

#include "music.h"

#include <atomic>
#include <cstring>
#include <string>

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

#include "guest_base.h"
#include "host.h"

namespace {

constexpr uint32_t kController = 0x82BA154C;   // -> the track controller
constexpr uint32_t kNext = 0x822CCBD8;         // (controller, 1): stop, next, play
constexpr uint32_t kStop = 0x822CC288;         // (controller)
constexpr uint32_t kPlayId = 0x822CC318;       // (controller, song id)

constexpr uint64_t kImageBase = 0x82000000ull;
constexpr uint64_t kImageSize = 0xC50000ull;
constexpr uint64_t kCodeBase = 0x82200000ull;

std::atomic<int> g_asked{0};   // 0 nothing, 1 next, 2 previous

uint8_t* Base() { return reinterpret_cast<uint8_t*>(NbaGuestBase()); }
uint32_t Load32(uint32_t at) {
  uint32_t v;
  std::memcpy(&v, Base() + at, 4);
  return __builtin_bswap32(v);
}
void Store32(uint32_t at, uint32_t v) {
  v = __builtin_bswap32(v);
  std::memcpy(Base() + at, &v, 4);
}
bool Plausible(uint32_t a) { return a >= 0x40000000u && a < 0xC0000000u; }

void Call(PPCContext& ctx, uint32_t fn, uint64_t a, uint64_t b = 0) {
  PPCFunc* f = *reinterpret_cast<PPCFunc**>(Base() + kImageBase + kImageSize + (uint64_t(fn) - kCodeBase) * 2);
  if (!f) {
    REXLOG_ERROR("music: no function at {:08X}", fn);
    return;
  }
  ctx.r3.u64 = a;
  ctx.r4.u64 = b;
  f(ctx, Base());
}

struct List {
  uint32_t controller = 0, entry = 0, begin = 0;
  int playlist = 0, count = 0, current = 0;
};

bool Current(List& l) {
  l.controller = Load32(kController);
  if (!Plausible(l.controller)) return false;
  l.playlist = int(Load32(l.controller + 24));
  const uint32_t lists = Load32(l.controller + 8);
  if (!Plausible(lists) || l.playlist < 0 || l.playlist > 8) return false;
  l.entry = lists + uint32_t(l.playlist) * 20;
  l.begin = Load32(l.entry);
  const uint32_t end = Load32(l.entry + 4);
  if (!Plausible(l.begin) || end < l.begin || end - l.begin > 4 * 64) return false;
  l.count = int((end - l.begin) / 4);
  l.current = int(Load32(l.entry + 16));
  return l.count > 0;
}

}  // namespace

void NbaMusicNext() { g_asked = 1; }
void NbaMusicPrevious() { g_asked = 2; }

bool NbaMusicNowPlaying(int* playlist, int* number, int* count) {
  List l;
  if (!Current(l)) return false;
  *playlist = l.playlist;
  *number = l.current % l.count + 1;
  *count = l.count;
  return true;
}

void NbaMusicPump(PPCRegister& r3) {
  {   // research: NBAJAM_MUSIC_LISTS=1 logs every playlist's song ids, and each change of song
    static const bool on = NbaEnvOn("NBAJAM_MUSIC_LISTS");
    static int last = -1;
    List l;
    if (on && Current(l)) {
      const int now = l.playlist * 1000 + l.current % l.count;
      if (now != last) {
        last = now;
        const uint32_t lists = Load32(l.controller + 8);
        for (int p = 0; p < 3; ++p) {
          const uint32_t e = lists + uint32_t(p) * 20, b = Load32(e), en = Load32(e + 4);
          std::string ids;
          for (uint32_t a = b; Plausible(b) && a < en && a < b + 4 * 64; a += 4) ids += " " + std::to_string(Load32(a));
          REXLOG_INFO("music lists: playlist {} (now at {}):{}", p, Load32(e + 16), ids);
        }
        REXLOG_INFO("music lists: playing playlist {} song {} (id {})", l.playlist, l.current % l.count,
                    Load32(l.begin + uint32_t(l.current % l.count) * 4));
      }
    }
  }
  const int asked = g_asked.exchange(0);
  if (!asked) return;
  List l;
  if (!Current(l)) {
    REXLOG_INFO("music: no track controller yet (controller 0x{:08X})", Load32(kController));
    return;
  }
  REXLOG_INFO("music: asked {} - controller 0x{:08X} playlist {} song {} of {}", asked, l.controller, l.playlist,
              l.current % l.count + 1, l.count);
  PPCContext& ctx = *reinterpret_cast<PPCContext*>(&r3);
  const PPCContext saved = ctx;   // the hook's caller carries on as if nothing happened
  if (asked == 1) {
    Call(ctx, kNext, l.controller, 1);
  } else {
    const int index = (l.current % l.count + l.count - 1) % l.count;
    const uint32_t id = Load32(l.begin + uint32_t(index) * 4);
    Call(ctx, kStop, l.controller);
    Call(ctx, kPlayId, l.controller, id);
    Store32(l.entry + 16, uint32_t(index));
  }
  ctx = saved;
  int pl, n, c;
  if (NbaMusicNowPlaying(&pl, &n, &c))
    REXLOG_INFO("music: {} - playlist {} song {} of {}", asked == 1 ? "next" : "previous", pl, n, c);
}

// Research: every read through sub_82552730 (NBAJAM_READ_LOG=1), e.g. which pieces of
// main_stream.mus the title screen plays.
void NbaFileReadSeen(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5, PPCRegister& r6) {
  (void)r4;
  static const bool on = NbaEnvOn("NBAJAM_READ_LOG");
  static std::atomic<int> n{0};
  if (!on || ++n > 20000) return;
  REXLOG_INFO("read: file 0x{:08X} len 0x{:X} offset 0x{:X}", r3.u32, r5.u32, r6.u64);
}
