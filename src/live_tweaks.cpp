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
#include "live_render.h"
#include "settings.h"
#include "sound_packs.h"
#include "player_swap.h"
#include "game_tweaks.h"
#include "effects.h"
#include "mem_watch.h"
#include "music.h"
#include "host.h"
#include "scripted_input.h"
#include "mod_picker.h"
#include "body_scale.h"
#include "demo_mode.h"

#include "guest_base.h"

#include <imgui.h>

#include <rex/logging.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <atomic>
#include <cfloat>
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
constexpr uint32_t kPad = 0x23c;       // the pad that controls the player: 0-3, -1 = the computer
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
  uint64_t seen = 0;      // when the panel first saw it
  bool sized = false;     // the kept head size has been put on it
  int pad = -1;           // the pad it had, while the computer plays it (game.cpu_only)
};

std::mutex g_lock;
std::vector<uint32_t> g_built;  // filled by the hook (guest thread)
class LiveTweaks;
LiveTweaks* g_panel = nullptr;  // the one panel, for the settings file
std::atomic<bool> g_reset_asked{false};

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
enum Target { kHeads, kShoes, kBodies, kHeadsShoes, kHeadsBodies, kBall, kHeadsBall, kTargets };
const char* kTargetNames[kTargets] = {"Heads", "Shoes", "Bodies", "Heads and shoes", "Heads and bodies", "Ball",
                                      "Heads and ball"};
const char* kStyleNames[kStyles] = {"Pulse (together)", "Wave (one after another)",
                                    "Wobble (random)", "Grow and pop"};

std::atomic<bool> g_overlay_open{false};
std::atomic<int> g_show_page{-2};   // asked for by the demo: a page, -1 closed, -2 nothing
std::atomic<float> g_show_scroll{-1.0f};   // and how far down it (0-1), -1 = leave it

// The front end's look (the mod picker's palette): dark navy plates, orange for what's chosen.
constexpr ImU32 kOrange = IM_COL32(255, 162, 60, 255);
const ImVec4 kOrangeV(1.0f, 0.635f, 0.235f, 1.0f);
const ImVec4 kPlate(0.027f, 0.047f, 0.082f, 0.94f);
const ImVec4 kRow(0.063f, 0.11f, 0.188f, 0.96f);
const ImVec4 kRowHot(0.227f, 0.157f, 0.07f, 0.96f);
const ImVec4 kEdge(0.149f, 0.212f, 0.306f, 1.0f);
const ImVec4 kNameV(0.96f, 0.97f, 0.98f, 1.0f);
const ImVec4 kQuietV(0.59f, 0.65f, 0.725f, 1.0f);
enum Page { kCameraPage, kArenaPage, kBodyPage, kPlayerPage, kGamePage, kFxPage, kSoundPage, kMorePage, kPages };
const char* kPageNames[kPages] = {"CAMERA", "ARENA", "BODY", "PLAYER", "GAME", "EFFECTS", "SOUND", "MORE"};
// XINPUT button bits
constexpr uint16_t kUp = 0x1, kDown = 0x2, kLeft = 0x4, kRight = 0x8, kBack = 0x20, kGuide = 0x400,
                   kLB = 0x100, kRB = 0x200, kA = 0x1000, kB = 0x2000;

class LiveTweaks : public rex::ui::ImGuiDialog {
 public:
  explicit LiveTweaks(rex::ui::ImGuiDrawer* drawer) : ImGuiDialog(drawer) { g_panel = this; }

  // A player object on court by record name ("jason_kidd"), not a reflection; 0 if none.
  uint32_t ObjectOf(const std::string& name) {
    std::lock_guard<std::mutex> guard(objects_lock_);
    for (const Player& p : players_)
      if (!p.reflection && p.name == name) return p.obj;
    return 0;
  }

  // Kept between runs (src/settings.cpp): the head size when it was set for everyone, the
  // animation, and the Big Head cheat's multiplier.
  void Settings(bool save) {
    const bool was_all = heads_all_, was_animating = animating_;
    const float was_head = head_;
    NbaSettingB(save, "heads.size_everyone", heads_all_);
    NbaSettingF(save, "heads.size", head_);
    NbaSettingI(save, "animate.style", style_);
    NbaSettingI(save, "animate.target", target_);
    NbaSettingF(save, "animate.low", lo_);
    NbaSettingF(save, "animate.high", hi_);
    NbaSettingF(save, "animate.speed", speed_);
    NbaSettingB(save, "animate.on", animating_);
    if (style_ < 0 || style_ >= kStyles) style_ = kPulse;
    if (!save && animating_ && !was_animating) t_ = 0;
    // a size or the animation changed from outside (the game's Settings screen, the demo):
    // every head gets its size again, and what the animation grew goes back
    if (!save && (was_all != heads_all_ || was_head != head_ || was_animating != animating_))
      resize_heads_ = true;
    if (target_ < 0 || target_ >= kTargets) target_ = kHeads;
    float m = kStockMultiplier;
    LoadF32(kBigHeadMultiplier, &m);
    const float was = m;
    NbaSettingF(save, "heads.big_head_cheat", m);
    if (!save && m != was && m > 0.05f && m < 10.0f) StoreF32(kBigHeadMultiplier, m);
    // Where the panel is and how big (in the 720-line layout, so it scales with the window)
    NbaSettingF(save, "panel.x", panel_x_);
    NbaSettingF(save, "panel.y", panel_y_);
    NbaSettingF(save, "panel.w", panel_w_);
    NbaSettingF(save, "panel.h", panel_h_);
    NbaSettingI(save, "panel.text", text_size_);
    NbaSettingB(save, "game.cpu_only", cpu_only_);
    if (!save) {
      text_size_ = std::clamp(text_size_, 0, kTextSizes - 1);
      place_panel_ = true;
    }
  }

 protected:
  void OnDraw(ImGuiIO& io) override {
    if (ImGui::IsKeyPressed(ImGuiKey_F10, false)) open_ = !open_;
    if (const int want = g_show_page.exchange(-2); want != -2) {
      open_ = want >= 0;
      if (want >= 0) page_ = want % kPages;
      scroll_to_ = g_show_scroll.exchange(-1.0f);
      scroll_frames_ = 3;   // the page's height is known once it has been drawn
    }
    {   // NBAJAM_OVERLAY_PAGE=n (tests): open on that page at start-up
      static const std::string want = NbaEnv("NBAJAM_OVERLAY_PAGE");
      static bool done = false;
      if (!done && !want.empty()) { done = true; open_ = true; page_ = std::atoi(want.c_str()) % kPages; }
      // NBAJAM_OVERLAY_CYCLE=ms (tests): step through the pages, one every ms
      static const int cycle = std::atoi(NbaEnv("NBAJAM_OVERLAY_CYCLE").c_str());
      if (cycle > 0) page_ = int(NbaNowMs() / uint64_t(cycle)) % kPages;
    }
    PadControl(io);
    // The game window hides the system cursor; ImGui draws its own while the
    // panel is up, and stops when it closes.
    if (open_ != cursor_) {
      io.MouseDrawCursor = open_;
      cursor_ = open_;
    }
    Collect();
    if (g_reset_asked.exchange(false)) DoResetAll();   // tests (NBAJAM_MUSIC_TEST ms:reset)
    NbaSettingsTick();
    NbaDemoTick(io);
    NbaPlayerSwapStart();
    NbaMemWatchStart();
    NbaLiveRenderDraw();   // our own players, if on (src/live_render.cpp)
    CpuOnly();
    if (resize_heads_ && !animating_) {
      resize_heads_ = false;
      NbaBodyAnimate(1.0f, 1.0f);
      NbaBallAnimate(0.0f);
      for (Player& p : players_) {
        StoreF32(p.obj + kHead, heads_all_ ? head_ : p.stock);
        p.sized = true;
      }
    }
    if (heads_all_ && head_ != 1.0f && !animating_) {
      const uint64_t now = NbaNowMs();
      for (Player& p : players_)
        if (!p.sized && now - p.seen > 1500) {
          StoreF32(p.obj + kHead, head_);
          p.sized = true;
        }
    }
    {   // NBAJAM_ANIM_TEST="ms|target|from|to|speed" (tests): start the panel's animation then
      static const std::string spec = NbaEnv("NBAJAM_ANIM_TEST");
      static const uint64_t t0 = NbaNowMs();
      static bool started = false;
      unsigned long long ms = 0;
      int target = 0;
      float lo = 1, hi = 1, speed = 1;
      if (!started && !spec.empty() && std::sscanf(spec.c_str(), "%llu|%d|%f|%f|%f", &ms, &target, &lo, &hi, &speed) == 5 &&
          NbaNowMs() - t0 >= ms && !players_.empty()) {
        started = true;
        target_ = std::clamp(target, 0, kTargets - 1);
        lo_ = lo; hi_ = hi; speed_ = speed;
        animating_ = true;
        t_ = 0;
      }
    }
    if (animating_) Animate(io.DeltaTime);
    NbaCameraInput(io);   // the free camera flies with the panel open or closed
    NbaBodyTick();
    NbaPlayerSwapFaces();
    if (!open_) NbaPlayerSwapNote();
    if (NbaCameraModeOn() && !open_) {   // a small reminder while the sticks are the camera's
      const ImVec2 ds = io.DisplaySize;
      ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y - 12.0f), ImGuiCond_Always, ImVec2(0.5f, 1.0f));
      ImGui::SetNextWindowBgAlpha(0.55f);
      ImGui::Begin("##cammode", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                   ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
      ImGui::TextUnformatted("CAMERA MODE   left stick move   right stick turn   LT/RT down/up   R3 reset   Share or B: back to the game");
      ImGui::End();
    }
    if (!open_) return;

    // Sized to the window: the front end is laid out for 720 lines. The panel can be moved
    // and resized with the mouse; where it is is kept in those 720-line units.
    const float layout = std::max(1.0f, std::min(3.0f, io.DisplaySize.y / 720.0f));
    const float s = layout * kTextScale[text_size_];
    if (layout != placed_at_) {   // first time, or the window changed size
      placed_at_ = layout;
      place_panel_ = true;
    }
    PushLook(s);
    if (place_panel_) {
      const float vw = io.DisplaySize.x / layout, vh = io.DisplaySize.y / layout;
      panel_w_ = std::clamp(panel_w_, 260.0f, vw);
      panel_h_ = std::clamp(panel_h_, 160.0f, vh);
      panel_x_ = std::clamp(panel_x_, 0.0f, vw - 60.0f);
      panel_y_ = std::clamp(panel_y_, 0.0f, vh - 60.0f);
      ImGui::SetNextWindowPos(ImVec2(panel_x_ * layout, panel_y_ * layout), ImGuiCond_Always);
      ImGui::SetNextWindowSize(ImVec2(panel_w_ * layout, panel_h_ * layout), ImGuiCond_Always);
      place_panel_ = false;
    }
    // the PLAYER and EFFECTS pages have wide rows: the panel is at least wide enough for them
    const float min_w = (page_ == kPlayerPage || page_ == kFxPage) ? 640.0f : page_ == kBodyPage ? 520.0f : 260.0f;
    if (panel_w_ < min_w && min_w * layout <= io.DisplaySize.x) {
      ImGui::SetNextWindowSize(ImVec2(min_w * layout, panel_h_ * layout), ImGuiCond_Always);
      if ((panel_x_ + min_w) * layout > io.DisplaySize.x)
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - min_w * layout, panel_y_ * layout), ImGuiCond_Always);
    }
    ImGui::SetNextWindowSizeConstraints(ImVec2(std::min(min_w * layout, io.DisplaySize.x), 160 * layout),
                                        io.DisplaySize);
    if (focus_) { ImGui::SetNextWindowFocus(); focus_ = false; }
    const bool shown = ImGui::Begin("##livetweaks", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse);
    {   // dragged or resized with the mouse: kept
      const ImVec2 at = ImGui::GetWindowPos(), size = ImGui::GetWindowSize();
      panel_x_ = at.x / layout;
      panel_y_ = at.y / layout;
      panel_w_ = size.x / layout;
      panel_h_ = size.y / layout;
    }
    if (shown) {
      if (scroll_to_ >= 0 && scroll_frames_ > 0) {   // the demo: show this part of the page
        ImGui::SetScrollY(scroll_to_ * ImGui::GetScrollMaxY());
        if (--scroll_frames_ == 0) scroll_to_ = -1.0f;
      }
      Header(s);
      switch (page_) {
        case kCameraPage: NbaCameraUi(); break;
        case kArenaPage: NbaLiveRenderArenaUi(); break;   // the new player look: court, sky, light
        case kBodyPage:   // the head with the other body parts
          NbaBodyUi();
          ImGui::SeparatorText("HEAD SIZE");
          Players();
          Heads();
          ImGui::SeparatorText("HEAD ANIMATION");
          Animation();
#ifdef _WIN32
          // The multiplier is in the game's read-only data, which only the Windows
          // path knows how to open safely (see Write).
          ImGui::SeparatorText("BIG HEAD CHEAT");
          BigHead();
#endif
          break;
        case kPlayerPage:
          ImGui::SeparatorText("SWAP PLAYERS");
          NbaPlayerSwapUi();
          NbaPlayerSwapFacesUi();
          ImGui::SeparatorText("CHARACTERS");
          NbaLiveRenderCharacterUi();
          ImGui::SeparatorText("STATS");
          NbaPlayerStatsUi();
          break;
        case kGamePage:
          NbaGameUi();
          ImGui::SeparatorText("WHO PLAYS");
          ImGui::Checkbox("The computer plays your players too", &cpu_only_);
          ImGui::TextDisabled("Sit back and watch: no one on court is yours.");
          ImGui::SeparatorText("CONTROLLER");
          NbaVibrationUi();
          break;
        case kFxPage:
          NbaFxUi();   // the game's own effects
          ImGui::SeparatorText("SHOW EFFECTS");
          NbaLiveRenderShowUi();   // ours, with the new player look
          break;
        case kSoundPage:
          Music();
          ImGui::SeparatorText("ANNOUNCER");
          NbaSoundUi();
          break;
        default:
          Panel();
          ResetAll();
      }
      Footer(s);
    }
    ImGui::End();
    PopLook();
  }

  // ---------------------------------------------------------- the game's look
  void PushLook(float s) {
    ImGui::PushFont(NbaTextFont(), 19.0f * s);
    const std::pair<ImGuiCol, ImVec4> colours[] = {
        {ImGuiCol_WindowBg, kPlate},        {ImGuiCol_Border, kOrangeV},
        {ImGuiCol_Text, kNameV},            {ImGuiCol_TextDisabled, kQuietV},
        {ImGuiCol_FrameBg, kRow},           {ImGuiCol_FrameBgHovered, kRowHot},
        {ImGuiCol_FrameBgActive, kRowHot},  {ImGuiCol_SliderGrab, kOrangeV},
        {ImGuiCol_SliderGrabActive, kOrangeV}, {ImGuiCol_CheckMark, kOrangeV},
        {ImGuiCol_Button, kRow},            {ImGuiCol_ButtonHovered, kRowHot},
        {ImGuiCol_ButtonActive, kRowHot},   {ImGuiCol_Header, kRowHot},
        {ImGuiCol_HeaderHovered, kRowHot},  {ImGuiCol_HeaderActive, kRowHot},
        {ImGuiCol_Separator, kEdge},        {ImGuiCol_NavCursor, kOrangeV},
        {ImGuiCol_PopupBg, kPlate},         {ImGuiCol_TableRowBg, kRow},
        {ImGuiCol_ScrollbarBg, kRow},       {ImGuiCol_ScrollbarGrab, kEdge},
        {ImGuiCol_ScrollbarGrabHovered, kOrangeV}, {ImGuiCol_ScrollbarGrabActive, kOrangeV},
        {ImGuiCol_ResizeGrip, kRow},        {ImGuiCol_ResizeGripHovered, kOrangeV},
        {ImGuiCol_ResizeGripActive, kOrangeV},
    };
    for (const auto& [c, v] : colours) ImGui::PushStyleColor(c, v);
    pushed_colours_ = int(std::size(colours));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14 * s, 12 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8 * s, 6 * s));
  }
  void PopLook() {
    ImGui::PopStyleVar(5);
    ImGui::PopStyleColor(pushed_colours_);
    ImGui::PopFont();
  }

  void Header(float s) {
    ImGui::PushFont(NbaDisplayFont(), 30.0f * s);
    ImGui::TextColored(kOrangeV, "LIVE TWEAKS");
    ImGui::PopFont();
    // the pages, LB / RB between them
    ImGui::PushFont(NbaDisplayFont(), 17.0f * s);
    for (int i = 0; i < kPages; ++i) {
      // on one line while they fit, then the next
      const float w = ImGui::CalcTextSize(kPageNames[i]).x;
      if (i) {
        ImGui::SameLine(0, 14 * s);
        if (ImGui::GetCursorPosX() + w > ImGui::GetContentRegionMax().x) ImGui::NewLine();
      }
      if (i == page_) {
        ImGui::TextColored(kOrangeV, "%s", kPageNames[i]);
      } else {
        ImGui::TextColored(kQuietV, "%s", kPageNames[i]);
        if (ImGui::IsItemClicked()) page_ = i;
      }
    }
    ImGui::PopFont();
    ImGui::Separator();
  }

  void Footer(float s) {
    ImGui::Separator();
    ImGui::PushFont(NbaTextFont(), 15.0f * s);
    ImGui::TextColored(kQuietV, "LB/RB page  A choose  B back  touchpad / hold BACK close");
    ImGui::PopFont();
  }

  // ---------------------------------------------------------- music
  void Music() {
    ImGui::SeparatorText("MUSIC");
    static const char* lists[] = {"Title screen", "Menus", "In game"};
    int pl, n, c;
    if (NbaMusicNowPlaying(&pl, &n, &c))
      ImGui::Text("%s: song %d of %d", pl >= 0 && pl < 3 ? lists[pl] : "Playlist", n, c);
    else
      ImGui::TextDisabled("(no music playing yet)");
    if (ImGui::Button("< Previous")) NbaMusicPrevious();
    ImGui::SameLine();
    if (ImGui::Button("Next >")) NbaMusicNext();
    ImGui::TextDisabled("Any time: hold BACK and press d-pad left / right.");
  }

  // ---------------------------------------------------------- the controller
  // The touchpad click (PS pads; guide on Xbox), or BACK held, or LT + BACK, opens and closes it (F10 from the keyboard). While it's open the
  // pad drives the panel - ImGui's own gamepad navigation, fed from the pad filter - and the
  // game is handed an untouched pad.
  void PadControl(ImGuiIO& io) {
    uint16_t buttons = 0;
    uint8_t lt = 0;
    NbaPadRaw(&buttons, &lt);
    const uint16_t pressed = uint16_t(buttons & ~last_buttons_);
    last_buttons_ = buttons;
    // BACK held on its own for half a second (or LT + BACK) opens / closes the panel. Any other
    // button during the hold (d-pad for songs, say) cancels it.
    bool toggle = (lt >= 128 && (pressed & kBack)) || (pressed & kGuide);   // guide = PS touchpad click
    const uint16_t released = uint16_t(last_back_ & ~buttons);
    last_back_ = buttons;
    if ((released & kBack) && !back_spoilt_ && !open_ && NbaNowMs() - back_since_ < 400) {
      NbaCameraModeToggle();   // a tap of BACK / Share: camera mode on or off
      return;
    }
    if (NbaCameraModeOn() && (pressed & kB) && !open_) {
      NbaCameraModeToggle();
      return;
    }
    if ((buttons & kBack) && (pressed & 0x0080)) {   // Share + R3: the game's own camera again
      NbaCameraDefault();
      back_spoilt_ = true;   // (not a Share tap as well)
      return;
    }
    if (NbaCameraModeOn() && (pressed & 0x0080) && !open_) {   // R3: the offset back to none
      NbaCameraResetOffset();
      return;
    }
    if (pressed & kBack) {
      back_since_ = NbaNowMs();
      back_spoilt_ = toggle;
    } else if (buttons & kBack) {
      if (buttons & ~kBack) back_spoilt_ = true;
      if (!back_spoilt_ && NbaNowMs() - back_since_ >= 500) {
        toggle = true;
        back_spoilt_ = true;   // once per hold
      }
    }
    if (toggle) {
      open_ = !open_;
      if (open_) focus_ = true;
      g_overlay_open = open_;
      return;
    }
    g_overlay_open = open_;
    // BACK + d-pad: left / right change song, up / down the next / previous player for the marked
    // one; BACK + RB / LB marks the next / previous player on court
    if (!open_ && (buttons & kBack)) {
      NbaPlayerSwapPeek();
      if (pressed & kRight) NbaMusicNext();
      if (pressed & kLeft) NbaMusicPrevious();
      if (pressed & kUp) NbaPlayerSwapPad(1);
      if (pressed & kDown) NbaPlayerSwapPad(-1);
      if (pressed & kRB) NbaPlayerSwapPad(kSwapMarkNext);
      if (pressed & kLB) NbaPlayerSwapPad(kSwapMarkPrevious);
    }
    // RB + d-pad (easier to reach): up / down the next / previous player, right / left pick
    // who; the game sees neither while RB is held (NbaInputFilter)
    if (!open_ && (buttons & kRB) && !(buttons & kBack) && NbaCameraInMatch()) {
      NbaPlayerSwapPeek();
      if (pressed & kUp) NbaPlayerSwapPad(1);
      if (pressed & kDown) NbaPlayerSwapPad(-1);
      if (pressed & kRight) NbaPlayerSwapPad(kSwapMarkNext);
      if (pressed & kLeft) NbaPlayerSwapPad(kSwapMarkPrevious);
    }
    if (!open_) {
      if (nav_on_) {
        io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
        nav_on_ = false;
      }
      return;
    }
    if (!nav_on_) {
      io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
      io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
      nav_on_ = true;
    }
    if (pressed & kLB) page_ = (page_ + kPages - 1) % kPages;
    if (pressed & kRB) page_ = (page_ + 1) % kPages;
    if ((pressed & kB) && !ImGui::IsAnyItemActive()) {   // B with nothing grabbed: close
      open_ = false;
      g_overlay_open = false;
      return;
    }
    io.AddKeyEvent(ImGuiKey_GamepadDpadUp, buttons & kUp);
    io.AddKeyEvent(ImGuiKey_GamepadDpadDown, buttons & kDown);
    io.AddKeyEvent(ImGuiKey_GamepadDpadLeft, buttons & kLeft);
    io.AddKeyEvent(ImGuiKey_GamepadDpadRight, buttons & kRight);
    io.AddKeyEvent(ImGuiKey_GamepadFaceDown, buttons & kA);
    io.AddKeyEvent(ImGuiKey_GamepadFaceRight, buttons & kB);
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
      p.seen = NbaNowMs();
      players_.push_back(p);
    }
    players_.erase(std::remove_if(players_.begin(), players_.end(),
                                  [](const Player& p) { return !IsPlayer(p.obj, nullptr); }),
                   players_.end());
    if (players_.empty()) animating_ = false;
    std::lock_guard<std::mutex> objects(objects_lock_);   // (a copy for other threads)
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
      bool picked = false;
      for (const Player& q : players_) picked = picked || (q.selected && !q.reflection);
      heads_all_ = !picked;   // only a size for everyone is kept for the next match
      for (Player& p : players_)
        if (Chosen(p)) { StoreF32(p.obj + kHead, head_); p.sized = true; }
    }
    ImGui::SameLine();
    if (ImGui::Button("Reset")) {
      animating_ = false;
      bool picked = false;
      for (const Player& q : players_) picked = picked || (q.selected && !q.reflection);
      if (!picked) { heads_all_ = false; head_ = 1.0f; }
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
        NbaBallAnimate(0.0f);
      } else if (!players_.empty()) {
        animating_ = true;
        t_ = 0;
      }
    }
  }

  void Animate(float dt) {
    t_ += dt;
    const bool heads = target_ == kHeads || target_ == kHeadsShoes || target_ == kHeadsBodies || target_ == kHeadsBall;
    const bool ball = target_ == kBall || target_ == kHeadsBall;
    const bool shoes = target_ == kShoes || target_ == kHeadsShoes;
    const bool bodies = target_ == kBodies || target_ == kHeadsBodies;
    {   // shoes and bodies: everyone together, on the first player's beat; kept to sane sizes
      const float tau = 6.2831853f;
      float x = style_ == kGrowPop ? std::fmod(speed_ * t_, 1.0f) : 0.5f - 0.5f * std::cos(tau * speed_ * t_);
      if (style_ == kGrowPop) x = x * x;
      const float v = lo_ + (hi_ - lo_) * x;
      NbaBodyAnimate(shoes ? std::clamp(v, 0.3f, 3.0f) : 1.0f, bodies ? std::clamp(v, 0.4f, 2.0f) : 1.0f);
      NbaBallAnimate(ball ? std::clamp(v, 0.25f, 6.0f) : 0.0f);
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

  // Every player the computer's (the demo): each player's pad number at +0x23c to -1, and back.
  void CpuOnly() {
    static const bool env = NbaEnvOn("NBAJAM_CPU_ONLY");
    const bool on = cpu_only_ || env;
    for (Player& p : players_) {
      if (p.reflection) continue;
      uint32_t pad = 0;
      if (!LoadU32(p.obj + kPad, &pad)) continue;
      if (on && pad < 4) {
        p.pad = int(pad);
        uint32_t none = 0xFFFFFFFFu;
        Write(At(p.obj + kPad), &none, 4);
        REXLOG_INFO("live tweaks: {} (pad {}) handed to the computer", p.name, pad);
      } else if (!on && p.pad >= 0) {
        const uint32_t be = __builtin_bswap32(uint32_t(p.pad));
        Write(At(p.obj + kPad), &be, 4);
        REXLOG_INFO("live tweaks: {} back to pad {}", p.name, p.pad);
        p.pad = -1;
      }
    }
  }

  // The panel itself: text size, and back to where it starts.
  void Panel() {
    ImGui::SeparatorText("DEMO");
    if (ImGui::Button(NbaDemoRunning() ? "Stop the demo (F8)" : "Start the demo (F8)")) NbaDemoToggle();
    ImGui::TextDisabled("Every feature in turn, with captions (demo_script.txt beside the game).");
    ImGui::SeparatorText("THIS PANEL");
    static const char* sizes[kTextSizes] = {"Small", "Normal", "Large", "Huge"};
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7);
    ImGui::Combo("Text size", &text_size_, sizes, kTextSizes);
    ImGui::SameLine();
    if (ImGui::Button("Panel back to its place")) ResetPanel();
    ImGui::TextDisabled("Drag the panel to move it; drag its edges or corner to resize it.");
  }
  void ResetPanel() {
    panel_x_ = 28.0f;
    panel_y_ = 70.0f;
    panel_w_ = 470.0f;
    panel_h_ = 580.0f;
    text_size_ = 1;
    place_panel_ = true;
  }

  // Everything in the panel back to how it starts: press twice (the first press asks).
  void ResetAll() {
    ImGui::SeparatorText("RESET");
    const uint64_t now = NbaNowMs();
    const bool asking = reset_asked_ && now - reset_asked_ < 4000;
    if (ImGui::Button(asking ? "Press again to reset everything" : "Reset everything")) {
      if (!asking) {
        reset_asked_ = now;
      } else {
        reset_asked_ = 0;
        DoResetAll();
      }
    }
    ImGui::TextDisabled("Camera, body, heads, animation and cheat values.");
  }

  void DoResetAll() {
    {
      {
        animating_ = false;
        NbaBodyAnimate(1.0f, 1.0f);
        NbaBallAnimate(0.0f);
        for (Player& p : players_) StoreF32(p.obj + kHead, p.stock);
        head_ = 1.0f;
        heads_all_ = false;
        style_ = kPulse;
        target_ = kHeads;
        lo_ = 0.4f; hi_ = 3.0f; speed_ = 1.0f; t_ = 0;
        StoreF32(kBigHeadMultiplier, kStockMultiplier);
        NbaBodyResetAll();
        NbaCameraResetAll();
        REXLOG_INFO("live tweaks: everything reset");
      }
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
  bool focus_ = false;
  bool resize_heads_ = false;
  bool cpu_only_ = false;
  float scroll_to_ = -1.0f;
  int scroll_frames_ = 0;
  bool nav_on_ = false;
  int page_ = kCameraPage;
  int pushed_colours_ = 0;
  uint16_t last_buttons_ = 0;
  uint64_t back_since_ = 0;
  uint16_t last_back_ = 0;
  bool back_spoilt_ = true;
  bool cursor_ = false;
  // The panel's place and size (720-line units) and text size; see OnDraw.
  static constexpr int kTextSizes = 4;
  static constexpr float kTextScale[kTextSizes] = {0.85f, 1.0f, 1.2f, 1.45f};
  float panel_x_ = 28.0f, panel_y_ = 70.0f, panel_w_ = 470.0f, panel_h_ = 580.0f;
  int text_size_ = 1;
  bool place_panel_ = true;
  float placed_at_ = 0.0f;
  std::vector<Player> players_;
  std::mutex objects_lock_;
  float head_ = 1.0f;
  bool heads_all_ = false;
  uint64_t reset_asked_ = 0;   // head_ was set for everyone (kept for later matches)
  int style_ = kPulse;
  int target_ = kHeads;
  float lo_ = 0.4f, hi_ = 3.0f, speed_ = 1.0f, t_ = 0;
  bool animating_ = false;
};

}  // namespace

void NbaLivePlayerBuilt(PPCRegister& r31) {
  {
    std::lock_guard<std::mutex> guard(g_lock);
    if (g_built.size() < 256) g_built.push_back(r31.u32);
  }
  static const bool watching = !NbaEnv("NBAJAM_MEM_WATCH").empty() || !NbaEnv("NBAJAM_DUMP_PLAYER").empty();
  if (watching) {
    REXLOG_INFO("mem watch: a player built at clock {:.1f} s", NbaNowMs() / 1000.0);
    bool refl = false;
    if (IsPlayer(r31.u32, &refl) && !refl) NbaMemWatchBuilt(r31.u32, NameOf(r31.u32));
  }
}

void NbaLiveTweaksCreate(rex::ui::ImGuiDrawer* drawer) {
  if (!drawer) return;
  new LiveTweaks(drawer);  // owned by the drawer from here on
  REXLOG_INFO("live tweaks: F10 opens the panel");
}

bool NbaOverlayWantsPad() { return g_overlay_open.load(); }
void NbaOverlayShow(int page, float scroll) {
  g_show_scroll = scroll;
  g_show_page = page;
}

void NbaOverlayResetAll() { g_reset_asked = true; }

uint32_t NbaLivePlayerObject(const std::string& name) {
  return g_panel ? g_panel->ObjectOf(name) : 0;
}

void NbaOverlaySettings(bool save) {
  if (g_panel) g_panel->Settings(save);
}
