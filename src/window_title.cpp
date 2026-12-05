// NBA JAM: On Fire Edition - what the window calls itself
//
// The window came up named after the executable, `nbajam_ofe`, which is what
// the runtime falls back to. It says the game's name now, and carries the
// frame rate after it.
//
// The number is the game's frame rate, not the window's. ImGui hands out a
// smoothed rate for free and it is the wrong one: it counts presented frames,
// which on a 120 Hz display is 120 whatever the game is doing, so it says the
// same thing whether the game is running well or badly.
//
// What is counted instead is the guest's own frame, at the one point in it
// this port already stands - the pad read that src/scripted_input.cpp sits on,
// which the game does once a frame. The rate is then frames over the wall
// clock between one rewrite and the next.
//
// The cost of that choice is that a loading screen the game does not poll
// through reads as nothing, because from the game's side nothing is happening.
//
// The dialog is only there to be called every frame; it draws nothing. The
// title is rewritten twice a second, which is often enough to watch and rare
// enough not to spend a window message per frame on.

#include "window_title.h"

#include <rex/logging.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <mutex>
#include <map>

#include "host.h"
#include "guest_base.h"

#include <imgui.h>

#include <atomic>
#include <cstdio>

#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/window.h>

namespace {

const std::string kTitle = "NBA JAM: On Fire Edition PC - OpenJam TE";

constexpr float kRewriteEvery = 0.5f;   // seconds

// Written from a guest thread, read from the UI thread.
std::atomic<uint64_t> g_guest_frames{0};

class FrameRateTitle : public rex::ui::ImGuiDialog {
 public:
  FrameRateTitle(rex::ui::ImGuiDrawer* drawer, rex::ui::Window* window)
      : ImGuiDialog(drawer), window_(window) {}

 protected:
  void OnDraw(ImGuiIO& io) override {
    since_ += io.DeltaTime;
    if (since_ < kRewriteEvery) {
      return;
    }
    const uint64_t frames = g_guest_frames.load(std::memory_order_relaxed);
    const double fps = double(frames - last_frames_) / double(since_);
    last_frames_ = frames;
    since_ = 0.0f;
    char text[128];
    std::snprintf(text, sizeof(text), "%s - %.0f fps", kTitle.c_str(), fps);
    window_->SetTitle(text);
  }

 private:
  rex::ui::Window* window_ = nullptr;
  uint64_t last_frames_ = 0;
  float since_ = kRewriteEvery;   // so the first frame writes it
};

}  // namespace

void NbaGuestFrame() {
  const uint64_t n = g_guest_frames.fetch_add(1, std::memory_order_relaxed) + 1;
  // NBAJAM_FPS_LOG=1: the game's frame rate once a second, with its slowest frame (ms).
  static const bool log = NbaEnvOn("NBAJAM_FPS_LOG");
  if (!log) return;
  static uint64_t start = NbaNowMs(), last_ms = start, last_n = 0, prev = start, worst = 0;
  const uint64_t now = NbaNowMs();
  worst = std::max(worst, now - prev);
  prev = now;
  if (now - last_ms >= 1000) {
    REXLOG_INFO("fps: {:.1f} (slowest frame {} ms) at {} s", double(n - last_n) * 1000.0 / double(now - last_ms), worst,
                (now - start) / 1000);
    last_ms = now;
    last_n = n;
    worst = 0;
  }
}

unsigned long long NbaGuestFrameCount() {
  return g_guest_frames.load(std::memory_order_relaxed);
}

const std::string& NbaWindowTitle() { return kTitle; }

void NbaTrackFrameRateInTitle(rex::ui::ImGuiDrawer* drawer,
                              rex::ui::Window* window) {
  if (!drawer || !window) {
    return;
  }
  // A dialog adds itself to the drawer and is owned by it from then on; this
  // one is never closed, so it lives as long as the drawer does.
  new FrameRateTitle(drawer, window);
}

// Research: NBAJAM_SLEEP_LOG=1 - once a second, each caller of the game's Sleep (by return address)
// with how many times it slept and for how long in all.
void NbaSleepSeen(PPCRegister& r3, PPCRegister& r12) {
  static const bool log = NbaEnvOn("NBAJAM_SLEEP_LOG");
  if (!log) return;
  static std::mutex m;
  static std::map<uint32_t, std::pair<int, uint64_t>> calls;
  static uint64_t last = NbaNowMs();
  std::lock_guard<std::mutex> g(m);
  auto& c = calls[r12.u32];
  ++c.first;
  c.second += r3.u32 == 0xFFFFFFFFu ? 0 : r3.u32;
  if (NbaNowMs() - last >= 1000) {
    last = NbaNowMs();
    std::string out;
    for (auto& [lr, v] : calls) out += fmt::format(" {:08X}:{}x/{}ms", lr, v.first, v.second);
    REXLOG_INFO("sleeps:{}", out);
    calls.clear();
  }
}

// Research: NBAJAM_DT_LOG=1 - the effect system's running time (a double at this+920, advanced by
// each frame's step) against the wall clock and the frame count, once a second.
void NbaFrameStepSeen(PPCRegister& r29) {
  static const bool log = NbaEnvOn("NBAJAM_DT_LOG");
  if (!log) return;
  uint64_t raw;
  std::memcpy(&raw, reinterpret_cast<uint8_t*>(NbaGuestBase()) + r29.u32 + 920, 8);
  raw = __builtin_bswap64(raw);
  double t;
  std::memcpy(&t, &raw, 8);
  static double t0 = -1;
  static uint64_t w0 = 0, calls = 0;
  ++calls;
  if (t0 < 0 || t < t0) { t0 = t; w0 = NbaNowMs(); calls = 0; return; }
  const uint64_t w = NbaNowMs();
  if (w - w0 >= 2000) {
    REXLOG_INFO("frame step: game time +{:.3f} s over {:.3f} s of wall clock in {} updates ({:.5f} s each)", t - t0,
                (w - w0) / 1000.0, calls, calls ? (t - t0) / calls : 0.0);
    t0 = t;
    w0 = w;
    calls = 0;
  }
}
