// NBA JAM: On Fire Edition - live tweaks overlay (F10)
//
// A small panel for changing things while a match is on: each player's head
// size, by hand or animated, and the Big Head cheat's multiplier.
//
// **Where the head size lives.** When a match starts the game builds an object
// for every player on court (and one for each player's floor reflection). The
// routine at guest 0x82817b10 copies HeadScale out of the player's ATTRIBDB
// record (+0x48 in the ge_gen3player layout) into the object at +0x104, and
// multiplies it by the float at guest 0x8214cd70 (1.6) when the Big Head cheat
// is on (+0x108). The renderer reads +0x104 every frame, so writing it changes
// the head on screen at once. ATTRIBDB itself is only read when the player is
// built, which is why editing the database mid-match does nothing.
//
// **Finding the players.** A mid-ASM hook at the routine's last instruction
// (0x82817b78, r31 = the object) records each one as it is built. Objects die
// with the match; one whose class pointer is no longer a player's is dropped.
//
// Guest memory is big-endian; everything here goes through Load/Store below.
// Nothing is written to disk, and everything returns to normal with the next
// match (the multiplier with the next launch).

#include "live_tweaks.h"
#include "camera.h"
#include "body_scale.h"

#include "guest_base.h"

#include <imgui.h>

#include <rex/logging.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {

constexpr uint32_t kPlayerClass = 0x8214dd00;      // vtable of a player
constexpr uint32_t kReflectionClass = 0x8214e1c0;  // and of its reflection
constexpr uint32_t kRecord = 0xd8;     // -> ATTRIBDB ge_gen3player record
constexpr uint32_t kHead = 0x104;      // float, read every frame
constexpr uint32_t kBigHeadOn = 0x108; // byte
constexpr uint32_t kRecordName = 0x3c; // record: -> player name string
constexpr uint32_t kRecordId = 0x40;   // record: PlayerId
constexpr uint32_t kBigHeadMultiplier = 0x8214cd70;
constexpr float kStockMultiplier = 1.6f;

// ------------------------------------------------------------ guest memory

// No __try here: Clang only catches a hardware fault inside __try when built
// with asynchronous exceptions, which this project is not. So memory is
// checked before it is touched instead.
#ifdef _WIN32
bool Usable(const void* p, size_t n, bool write) {
  MEMORY_BASIC_INFORMATION mbi{};
  if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
  if (reinterpret_cast<const uint8_t*>(p) + n >
      reinterpret_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize)
    return false;
  const DWORD prot = mbi.Protect & 0xff;
  if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
  if (write)
    return prot == PAGE_READWRITE || prot == PAGE_EXECUTE_READWRITE ||
           prot == PAGE_WRITECOPY || prot == PAGE_EXECUTE_WRITECOPY;
  return prot != 0;
}
#endif

bool Read(void* to, const void* from, size_t n) {
#ifdef _WIN32
  if (!Usable(from, n, false)) return false;
#endif
  memcpy(to, from, n);
  return true;
}

bool Write(void* to, const void* from, size_t n) {
#ifdef _WIN32
  if (Usable(to, n, true)) {
    memcpy(to, from, n);
    return true;
  }
  // The game's read-only data (the Big Head multiplier lives there): open the
  // page for the length of the write and put its protection back.
  if (!Usable(to, n, false)) return false;
  DWORD old = 0;
  if (!VirtualProtect(to, n, PAGE_READWRITE, &old)) return false;
  memcpy(to, from, n);
  VirtualProtect(to, n, old, &old);
  return true;
#else
  memcpy(to, from, n);
  return true;
#endif
}

uint8_t* At(uint32_t guest) {
  return reinterpret_cast<uint8_t*>(NbaGuestBase() + guest);
}

bool LoadU32(uint32_t guest, uint32_t* out) {
  uint32_t v;
  if (!guest || !Read(&v, At(guest), 4)) return false;
  *out = __builtin_bswap32(v);
  return true;
}

bool LoadF32(uint32_t guest, float* out) {
  uint32_t v;
  if (!LoadU32(guest, &v)) return false;
  std::memcpy(out, &v, 4);
  return true;
}

bool StoreF32(uint32_t guest, float f) {
  uint32_t v;
  std::memcpy(&v, &f, 4);
  v = __builtin_bswap32(v);
  return guest && Write(At(guest), &v, 4);
}

// --------------------------------------------------------------- players

struct Player {
  uint32_t obj = 0;
  bool reflection = false;
  float stock = 1.0f;     // head size as built
  std::string name;
  bool selected = false;
};

std::mutex g_lock;
std::vector<uint32_t> g_built;  // filled by the hook (guest thread)

std::string NameOf(uint32_t obj) {
  uint32_t rec = 0, str = 0, id = 0;
  if (LoadU32(obj + kRecord, &rec) && LoadU32(rec + kRecordName, &str) && str) {
    char buf[48]{};
    if (Read(buf, At(str), sizeof(buf) - 1)) {
      bool ok = buf[0] != 0;
      for (char* c = buf; *c; ++c) ok = ok && *c >= 0x20 && *c < 0x7f;
      if (ok) return buf;
    }
  }
  if (rec && LoadU32(rec + kRecordId, &id)) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "Player #%u", id);
    return buf;
  }
  return "Player";
}

bool IsPlayer(uint32_t obj, bool* reflection) {
  uint32_t cls = 0;
  if (!LoadU32(obj, &cls)) return false;
  if (reflection) *reflection = cls == kReflectionClass;
  return cls == kPlayerClass || cls == kReflectionClass;
}

// ------------------------------------------------------------------ panel

enum Style { kPulse, kWave, kWobble, kGrowPop, kStyles };
// What the animation grows: heads of the chosen players; shoes and bodies of everyone.
enum Target { kHeads, kShoes, kBodies, kHeadsShoes, kHeadsBodies, kTargets };
const char* kTargetNames[kTargets] = {"Heads", "Shoes", "Bodies", "Heads and shoes", "Heads and bodies"};
const char* kStyleNames[kStyles] = {"Pulse (together)", "Wave (one after another)",
                                    "Wobble (random)", "Grow and pop"};

class LiveTweaks : public rex::ui::ImGuiDialog {
 public:
  explicit LiveTweaks(rex::ui::ImGuiDrawer* drawer) : ImGuiDialog(drawer) {}

 protected:
  void OnDraw(ImGuiIO& io) override {
    if (ImGui::IsKeyPressed(ImGuiKey_F10, false)) open_ = !open_;
    // The game window hides the system cursor; ImGui draws its own while the
    // panel is up, and stops when it closes.
    if (open_ != cursor_) {
      io.MouseDrawCursor = open_;
      cursor_ = open_;
    }
    Collect();
    if (animating_) Animate(io.DeltaTime);
    NbaCameraInput(io);   // the free camera flies with the panel open or closed
    NbaBodyTick();
    if (!open_) return;

    ImGui::SetNextWindowSize(ImVec2(380, 0), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(40, 80), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Live tweaks (F10)", &open_)) {
      ImGui::End();
      return;
    }
    ImGui::SeparatorText("Camera");
    NbaCameraUi();
    Players();
    if (ImGui::CollapsingHeader("Body parts")) NbaBodyUi();
    ImGui::SeparatorText("Head size");
    Heads();
    ImGui::SeparatorText("Animate");
    Animation();
#ifdef _WIN32
    // The multiplier is in the game's read-only data, which only the Windows
    // path knows how to open safely (see Write).
    ImGui::SeparatorText("Big Head cheat");
    BigHead();
#endif
    ImGui::End();
  }

 private:
  // New objects from the hook, and the dead ones gone.
  void Collect() {
    std::vector<uint32_t> fresh;
    {
      std::lock_guard<std::mutex> guard(g_lock);
      fresh.swap(g_built);
    }
    for (uint32_t obj : fresh) {
      bool refl = false;
      if (!IsPlayer(obj, &refl)) continue;
      // a new match can build a player where an old one used to be
      players_.erase(std::remove_if(players_.begin(), players_.end(),
                                    [&](const Player& p) { return p.obj == obj; }),
                     players_.end());
      Player p;
      p.obj = obj;
      p.reflection = refl;
      LoadF32(obj + kHead, &p.stock);
      p.name = NameOf(obj);
      players_.push_back(p);
    }
    players_.erase(std::remove_if(players_.begin(), players_.end(),
                                  [](const Player& p) { return !IsPlayer(p.obj, nullptr); }),
                   players_.end());
    if (players_.empty()) animating_ = false;
    std::vector<std::pair<std::string, uint32_t>> court;
    for (const Player& q : players_)
      if (!q.reflection) court.emplace_back(q.name, q.obj);
    NbaCameraPlayers(court);
  }

  bool Chosen(const Player& p) const {
    bool any = false;
    for (const Player& q : players_) any = any || (q.selected && !q.reflection);
    if (!any) return true;
    if (!p.reflection) return p.selected;
    // a reflection follows the player it reflects (same name)
    for (const Player& q : players_)
      if (!q.reflection && q.name == p.name) return q.selected;
    return false;
  }

  void Players() {
    int shown = 0;
    for (Player& p : players_) {
      if (p.reflection) continue;
      float now = 0;
      LoadF32(p.obj + kHead, &now);
      char label[96];
      std::snprintf(label, sizeof(label), "%-24s %5.2f##%08x", p.name.c_str(), now, p.obj);
      if (ImGui::Selectable(label, p.selected)) p.selected = !p.selected;
      ++shown;
    }
    if (!shown) {
      ImGui::TextWrapped("No players yet. Start a match: players are picked up as "
                         "the game builds them.");
    } else {
      ImGui::TextDisabled("Click names to pick; none picked = everyone.");
    }
  }

  void Heads() {
    ImGui::SetNextItemWidth(-70);
    if (ImGui::SliderFloat("##head", &head_, 0.05f, 6.0f, "%.2f") && !animating_) {
      for (Player& p : players_)
        if (Chosen(p)) StoreF32(p.obj + kHead, head_);
    }
    ImGui::SameLine();
    if (ImGui::Button("Reset")) {
      animating_ = false;
      for (Player& p : players_)
        if (Chosen(p)) StoreF32(p.obj + kHead, p.stock);
    }
  }

  void Animation() {
    ImGui::SetNextItemWidth(-1);
    ImGui::Combo("##target", &target_, kTargetNames, kTargets);
    ImGui::SetNextItemWidth(-1);
    ImGui::Combo("##style", &style_, kStyleNames, kStyles);
    ImGui::SetNextItemWidth(-1);
    ImGui::DragFloatRange2("##range", &lo_, &hi_, 0.02f, 0.05f, 8.0f, "from %.2f", "to %.2f");
    ImGui::SetNextItemWidth(-1);
    ImGui::SliderFloat("##speed", &speed_, 0.05f, 6.0f, "%.2f cycles/s");
    if (ImGui::Button(animating_ ? "Stop" : "Start", ImVec2(-1, 0))) {
      if (animating_) {
        animating_ = false;
        for (Player& p : players_)
          if (Chosen(p)) StoreF32(p.obj + kHead, p.stock);
        NbaBodyAnimate(1.0f, 1.0f);
      } else if (!players_.empty()) {
        animating_ = true;
        t_ = 0;
      }
    }
  }

  void Animate(float dt) {
    t_ += dt;
    const bool heads = target_ == kHeads || target_ == kHeadsShoes || target_ == kHeadsBodies;
    const bool shoes = target_ == kShoes || target_ == kHeadsShoes;
    const bool bodies = target_ == kBodies || target_ == kHeadsBodies;
    {   // shoes and bodies: everyone together, on the first player's beat; kept to sane sizes
      const float tau = 6.2831853f;
      float x = style_ == kGrowPop ? std::fmod(speed_ * t_, 1.0f) : 0.5f - 0.5f * std::cos(tau * speed_ * t_);
      if (style_ == kGrowPop) x = x * x;
      const float v = lo_ + (hi_ - lo_) * x;
      NbaBodyAnimate(shoes ? std::clamp(v, 0.3f, 3.0f) : 1.0f, bodies ? std::clamp(v, 0.4f, 2.0f) : 1.0f);
    }
    if (!heads) return;
    std::vector<std::string> order;
    for (const Player& p : players_)
      if (!p.reflection && Chosen(p)) order.push_back(p.name);
    const float n = float((std::max)(size_t(1), order.size()));
    for (Player& p : players_) {
      if (!Chosen(p)) continue;
      size_t i = std::find(order.begin(), order.end(), p.name) - order.begin();
      const float phase = float(i) / n;
      const float tau = 6.2831853f;
      float x = 0;
      switch (style_) {
        case kPulse: x = 0.5f - 0.5f * std::cos(tau * speed_ * t_); break;
        case kWave: x = 0.5f - 0.5f * std::cos(tau * (speed_ * t_ - phase)); break;
        case kWobble: {
          const float f = 0.6f + 0.13f * float(i % 7), p0 = 1.7f * float(i);
          x = 0.5f + 0.25f * std::sin(tau * speed_ * f * t_ + p0) +
              0.25f * std::sin(tau * speed_ * 2.3f * f * t_ + 2 * p0);
          break;
        }
        default: {
          x = std::fmod(speed_ * t_ + phase, 1.0f);
          x = x * x;
        }
      }
      StoreF32(p.obj + kHead, lo_ + (hi_ - lo_) * x);
    }
  }

  void BigHead() {
    float m = kStockMultiplier;
    LoadF32(kBigHeadMultiplier, &m);
    ImGui::SetNextItemWidth(-70);
    if (ImGui::SliderFloat("##mult", &m, 0.1f, 8.0f, "x %.2f"))
      StoreF32(kBigHeadMultiplier, m);
    ImGui::SameLine();
    if (ImGui::Button("Stock")) StoreF32(kBigHeadMultiplier, kStockMultiplier);
    ImGui::TextDisabled("Used from the next match, with the cheat on.");
  }

  bool open_ = false;
  bool cursor_ = false;
  std::vector<Player> players_;
  float head_ = 1.0f;
  int style_ = kPulse;
  int target_ = kHeads;
  float lo_ = 0.4f, hi_ = 3.0f, speed_ = 1.0f, t_ = 0;
  bool animating_ = false;
};

}  // namespace

void NbaLivePlayerBuilt(PPCRegister& r31) {
  std::lock_guard<std::mutex> guard(g_lock);
  if (g_built.size() < 256) g_built.push_back(r31.u32);
}

void NbaLiveTweaksCreate(rex::ui::ImGuiDrawer* drawer) {
  if (!drawer) return;
  new LiveTweaks(drawer);  // owned by the drawer from here on
  REXLOG_INFO("live tweaks: F10 opens the panel");
}
