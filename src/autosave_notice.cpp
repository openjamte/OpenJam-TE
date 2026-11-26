// NBA JAM: On Fire Edition - answer the autosave notice by itself
//
// Every boot, after Press Start, the game puts up a system notice that it
// saves automatically and waits for A. It is a TRC popup: native code asks the
// front end (framework.ast, TRCManager.HandleTRCDisplayPopup) to show it, and
// pressing A runs _global.Bounce_TRC.SetPopupOption in commonpopup.ast, which
// tells the native side the player saw it.
//
// Answering it from the menu scripts would mean adding code to them, and the
// runtime does not accept a front-end file that has grown (see the
// nbajam-ofe-tools LEARNINGS, "Growing menu files"). So it is answered the way
// a player would: by pressing A.
//
// **Knowing it is up.** Its name, "SL_AutoSaveAlwaysOn", is a literal in the
// game's read-only data at 0x821B3FD0, and the only time anything reads it is
// when the notice is being built: a hardware watchpoint on those bytes caught
// the guest's string constructor (sub_824CED18) copying them, from the code
// that hands the popup to the front end, and nothing else. A hook on that
// constructor's entry compares one register with that address.
//
// **Pressing A.** The way src/scripted_input.cpp drives the menus: pad 0 is
// presented as a connected pad holding A, then holding nothing, for a moment
// each. That poll never sees a real controller (the runtime answers it "not
// connected"; real pads reach the game by another route), so nothing the
// player is doing is overridden. The popup ignores input for a moment after it
// opens, so the press comes a little later, once. If it lands too early
// nothing happens and the player presses A as before.
//
// NBAJAM_AUTOSAVE_NOTICE=0 turns it off; NBAJAM_AUTOSAVE_NOTICE_MS sets the
// delay before the press (default 200; 150 measured to work, 10 not).

#include "autosave_notice.h"

#include "host.h"

#include <rex/logging.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <string>

namespace {

constexpr uint32_t kNoticeName = 0x821B3FD0;  // "SL_AutoSaveAlwaysOn"
constexpr uint64_t kHoldMs = 150;
constexpr uint16_t kA = 0x1000;
constexpr uint64_t kDone = ~0ull;

// 0 = not seen yet; kDone = answered; anything else = when it was seen.
std::atomic<uint64_t> g_seen_at{0};
std::atomic<bool> g_pad_shown{false};

bool Wanted() {
  static const bool on = NbaEnv("NBAJAM_AUTOSAVE_NOTICE") != "0";
  return on;
}

// How long after the notice is built to press A. Too early and the popup is
// still opening and drops the press (the player then presses A as before).
uint64_t PressAfterMs() {
  static const uint64_t ms = [] {
    const std::string v = NbaEnv("NBAJAM_AUTOSAVE_NOTICE_MS");
    const uint64_t n = v.empty() ? 0 : strtoull(v.c_str(), nullptr, 10);
    return n ? n : uint64_t(200);
  }();
  return ms;
}

}  // namespace

void NbaAutosaveNoticeString(PPCRegister& r5) {
  if (r5.u32 != kNoticeName || !Wanted()) return;
  // Each time it is put up, including again later in the same session (after
  // a sign-out sends the game back to the title, say). Not while a press is
  // already on its way.
  uint64_t was = g_seen_at.load();
  if (was != 0 && was != kDone) return;
  if (g_seen_at.compare_exchange_strong(was, NbaNowMs())) {
    REXLOG_INFO("autosave notice: shown; pressing A for the player in {} ms", PressAfterMs());
  }
}

int NbaAutosaveNoticeButtons() {
  const uint64_t seen = g_seen_at.load(std::memory_order_relaxed);
  // Once a pad has been presented it stays, holding nothing, as the test
  // harness's does: the game is never shown a controller that vanishes.
  const int idle = g_pad_shown.load(std::memory_order_relaxed) ? 0 : -1;
  if (seen == 0 || seen == kDone) return idle;
  const uint64_t t = NbaNowMs() - seen;
  const uint64_t at = PressAfterMs();
  if (t < at) return idle;
  g_pad_shown.store(true, std::memory_order_relaxed);
  if (t < at + kHoldMs) return kA;
  if (t < at + 2 * kHoldMs) return 0;   // let go
  g_seen_at.store(kDone, std::memory_order_relaxed);
  REXLOG_INFO("autosave notice: pressed A");
  return 0;
}
