// NBA JAM: On Fire Edition - a renderer of our own for the players (prototype)
//
// The players drawn by us, not by the game: the stock body, jersey and shoes (exported from
// ge_player_big.ast by tools/pose_research/export_live_model.py in the editor repo) skinned on
// the CPU with the live skeletons the game poses each frame (src/live_pose.cpp), seen through
// the game's own camera and lit our way. With Vulkan they are drawn inside the game's 3D pass,
// in place of its player draws (src/draw_hook.cpp, SDK patch 0017), with its depth buffer: the
// game's heads sit on our necks, the ball and the HUD sort right. Otherwise (D3D12, or
// NBAJAM_LIVE_RENDER_OVERLAY=1) they are an overlay (ImGui's background list) with no depth
// buffer, triangles back to front.
//
// NBAJAM_LIVE_RENDER=1 (or the Camera page's switch) turns it on; the model comes from
// NBAJAM_LIVE_MODEL or live_model.bin beside the executable.

#include "live_render.h"

#include "camera.h"
#include "draw_hook.h"
#include "host.h"
#include "live_pose.h"
#include "player_swap.h"

#include <imgui.h>
#include <rex/graphics/draw_observer.h>
#include <rex/logging.h>
#include <rex/ui/immediate_drawer.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace {

struct Bone {
  int16_t joint[2];   // in 59- and 61-joint skeletons
  float inv[16];      // inverse bind, column-vector, row-major
};
struct Vertex {
  float pos[3], nrm[3], uv[2];
  uint8_t bone[4];
  float w[4];
};
struct Part {
  std::string name;
  uint32_t role = 3;   // 0 skin, 1 jersey, 2 shoes
  int build = 0;       // 0 average, 1 thin, 2 ripped (by name: THIN_BODY, RIPPED_SHOES, ...)
  std::vector<Bone> bones;
  std::vector<Vertex> verts;
  std::vector<uint16_t> tris;
};

std::vector<Part> g_parts;
bool g_have_build[3] = {};   // which builds the model file has (an old one: average only)
bool g_loaded = false, g_load_failed = false;
std::atomic<bool> g_on{false};
std::atomic<bool> g_cull{true};
std::atomic<bool> g_hide_game{true};
// Game updates back to show: the picture trails the newest pose by one (measured with
// NBAJAM_LIVE_RENDER_COMPARE - the game's running players sit under the pose one update old)
constexpr int kDelay = 1;

// What the last few draws saw - the skeletons and the camera - so one a few draws old can be shown
struct Seen {
  bool ok = false;
  float V[16], P[16];
  int n = 0;
  NbaLiveSkeleton skels[8];
};
constexpr int kSeen = 10;
Seen g_seen[kSeen];
int g_seen_at = 0;

template <typename T>
bool Get(std::ifstream& f, T* v, size_t n = 1) {
  return bool(f.read(reinterpret_cast<char*>(v), std::streamsize(sizeof(T) * n)));
}

bool Load() {
  if (g_loaded || g_load_failed) return g_loaded;
  std::filesystem::path path = NbaPathFromUtf8(NbaEnv("NBAJAM_LIVE_MODEL"));
  if (path.empty()) path = NbaExeDir() / "live_model.bin";
  std::ifstream f(path, std::ios::binary);
  char magic[4];
  uint32_t version = 0, parts = 0;
  if (!f || !Get(f, magic, 4) || std::memcmp(magic, "LMDL", 4) != 0 || !Get(f, &version) || version != 1 ||
      !Get(f, &parts) || parts > 16) {
    REXLOG_ERROR("live render: no model at {}", path.string());
    g_load_failed = true;
    return false;
  }
  for (uint32_t i = 0; i < parts; ++i) {
    Part p;
    char name[32];
    uint32_t nb, nv, nt;
    if (!Get(f, name, 32) || !Get(f, &p.role) || !Get(f, &nb) || !Get(f, &nv) || !Get(f, &nt) || nb > 255 ||
        nv > 65535 || nt > 65535) {
      g_load_failed = true;
      return false;
    }
    p.name.assign(name, strnlen(name, 32));
    p.build = p.name.rfind("THIN_", 0) == 0 ? 1 : p.name.rfind("RIPPED_", 0) == 0 ? 2 : 0;
    p.bones.resize(nb);
    for (Bone& b : p.bones)
      if (!Get(f, b.joint, 2) || !Get(f, b.inv, 16)) { g_load_failed = true; return false; }
    p.verts.resize(nv);
    for (Vertex& v : p.verts)
      if (!Get(f, v.pos, 3) || !Get(f, v.nrm, 3) || !Get(f, v.uv, 2) || !Get(f, v.bone, 4) || !Get(f, v.w, 4)) {
        g_load_failed = true;
        return false;
      }
    p.tris.resize(size_t(nt) * 3);
    if (!Get(f, p.tris.data(), p.tris.size())) { g_load_failed = true; return false; }
    for (uint16_t t : p.tris)
      if (t >= nv) { g_load_failed = true; return false; }
    for (const Vertex& v : p.verts)
      for (int k = 0; k < 4; ++k)
        if (v.bone[k] >= nb) { g_load_failed = true; return false; }
    REXLOG_INFO("live render: {} - {} vertices, {} triangles, {} bones", p.name, nv, nt, nb);
    g_parts.push_back(std::move(p));
  }
  g_loaded = true;
  for (const Part& p : g_parts) g_have_build[p.build] = true;
  return true;
}

// 3x4 affine, column-vector: out = M * [v 1]
struct Mat {
  float m[3][4];
};

Mat JointMatrix(const NbaLiveSkeleton& k, int j) {
  float x = k.q[j][0], y = k.q[j][1], z = k.q[j][2], w = k.q[j][3];
  const float n = std::sqrt(x * x + y * y + z * z + w * w);
  if (n > 0) { x /= n; y /= n; z /= n; w /= n; }
  const float s = k.s[j];
  Mat r;
  r.m[0][0] = (1 - 2 * (y * y + z * z)) * s; r.m[0][1] = 2 * (x * y - z * w) * s; r.m[0][2] = 2 * (x * z + y * w) * s;
  r.m[1][0] = 2 * (x * y + z * w) * s; r.m[1][1] = (1 - 2 * (x * x + z * z)) * s; r.m[1][2] = 2 * (y * z - x * w) * s;
  r.m[2][0] = 2 * (x * z - y * w) * s; r.m[2][1] = 2 * (y * z + x * w) * s; r.m[2][2] = (1 - 2 * (x * x + y * y)) * s;
  for (int i = 0; i < 3; ++i) r.m[i][3] = k.p[j][i];
  return r;
}

Mat Mul(const Mat& a, const float b[16]) {   // a (3x4, last row 0001) * b (4x4)
  Mat r;
  for (int i = 0; i < 3; ++i)
    for (int c = 0; c < 4; ++c)
      r.m[i][c] = a.m[i][0] * b[c] + a.m[i][1] * b[4 + c] + a.m[i][2] * b[8 + c] + a.m[i][3] * b[12 + c];
  return r;
}

struct Out {
  ImVec2 at, uv;
  float depth;   // clip w
  ImU32 colour;
  bool front;
  float clip[4];
};

// In the game's own 3D pass (the default with Vulkan; NBAJAM_LIVE_RENDER_OVERLAY=1 for the old
// overlay, which D3D12 gets too): the mesh goes to the GPU backend, which draws it in place of
// the game's player draws (src/draw_hook.cpp), into its targets with its depth buffer.
bool InPass() {
  static const bool overlay = NbaEnvOn("NBAJAM_LIVE_RENDER_OVERLAY");
  return !overlay && rex::graphics::ExternalDrawSupported();
}
std::atomic<bool> g_mesh_live{false};   // a mesh is out for the backend to draw
struct Tri {
  uint32_t a, b, c;
  float depth;
};

std::vector<Out> g_out;
std::vector<Tri> g_tris;

float Clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

// ------------------------------------------------------------------ what they wear
//
// Each player's own kit: the match team's jersey, his shoes, and his skin tone (from his face
// photo; the body texture is a mask the game tints). The pictures come out of ge_player_big.ast
// (player_swap reads and decodes them) into one atlas, so all players stay one sorted draw:
// a 512 x 1024 column per player - jersey on top, shoes under it - and a white patch for skin.
constexpr int kAtlasW = 2048, kAtlasH = 1024, kDressed = 4;
constexpr float kWhiteU = 2044.0f / kAtlasW, kWhiteV = 1020.0f / kAtlasH;   // (2040-2047, 1016-1023)

rex::ui::ImmediateDrawer* g_drawer = nullptr;
std::unique_ptr<rex::ui::ImmediateTexture> g_atlas;
std::vector<std::pair<uint64_t, std::unique_ptr<rex::ui::ImmediateTexture>>> g_retired;   // (in flight a while)
bool g_atlas_dirty = false;

struct Pic {
  int w = 0, h = 0;
  std::vector<uint8_t> rgba;   // empty: not there
};
std::map<std::string, Pic> g_pics;

struct Dressed {
  uint32_t skeleton = 0;
  std::string who;
  bool have = false;   // the kit is known
  NbaPlayerKit kit;
  float skin[3] = {0.55f, 0.38f, 0.28f};
  bool skin_done = false;
  // his name and number as the game lettered them (draw_hook.h; in the pass only - the
  // textures are read from the GPU's memory)
  enum { kLook, kAsked, kLettered, kNoLetters } letters = kLook;
  int letter_tries = 0;
  uint64_t letter_at = 0;
  NbaJerseyLettering lettering;
  std::vector<uint8_t> name_raw, number_raw;   // as read, until both are in
  Pic name, number;
  std::vector<uint8_t> jersey;                 // his jersey's 512 x 512 square, lettered
};
Dressed g_dressed[kDressed];

// ---- lettering: the game's name and number textures painted onto his jersey picture

// A 32-bit texture's texel in the Xenos tiled layout: its byte offset (pitch in texels)
uint32_t TiledOffset32(uint32_t x, uint32_t y, uint32_t pitch) {
  constexpr uint32_t b = 2;   // log2 of 4 bytes
  uint32_t macro = ((y >> 5) * (pitch >> 5)) << (b + 7);
  uint32_t micro = ((y & 6) << 2) << b;
  const uint32_t outer = macro + ((micro & ~0xFu) << 1) + (micro & 0xF) + ((y & 8) << (3 + b)) + ((y & 1) << 4);
  macro = (x >> 5) << (b + 7);
  micro = (x & 7) << b;
  const uint32_t off = outer + macro + ((micro & ~0xFu) << 1) + (micro & 0xF);
  return ((off & ~0x1FFu) << 3) + ((off & 0x1C0) << 2) + (off & 0x3F) + ((y & 16) << 7) +
         (((((y & 8) >> 2) + (x >> 3)) & 3) << 6);
}

struct FetchInfo {
  uint32_t at = 0, w = 0, h = 0, pitch = 0, bytes = 0;
  bool ok = false;   // 2D, 8_8_8_8, tiled
};
FetchInfo Fetch(const uint32_t f[6]) {
  FetchInfo i;
  i.at = f[1] & 0x1FFFF000u;
  i.w = (f[2] & 0x1FFF) + 1;
  i.h = ((f[2] >> 13) & 0x1FFF) + 1;
  i.pitch = ((f[0] >> 22) & 0x1FF) * 32;
  i.bytes = i.pitch * ((i.h + 31) & ~31u) * 4;
  i.ok = (f[0] & 3) == 2 && (f[1] & 0x3F) == 6 && (f[0] >> 31) && i.pitch >= i.w && i.w <= 2048 && i.h <= 2048;
  return i;
}

// The bytes as in memory (big-endian ARGB words) -> RGBA; false if nothing is drawn in it
bool Untile(const std::vector<uint8_t>& raw, const FetchInfo& f, Pic* out) {
  if (raw.size() < f.bytes) return false;
  out->w = int(f.w);
  out->h = int(f.h);
  out->rgba.assign(size_t(f.w) * f.h * 4, 0);
  bool any = false;
  for (uint32_t y = 0; y < f.h; ++y)
    for (uint32_t x = 0; x < f.w; ++x) {
      const uint8_t* s = &raw[TiledOffset32(x, y, f.pitch)];
      uint8_t* o = &out->rgba[(size_t(y) * f.w + x) * 4];
      o[0] = s[1], o[1] = s[2], o[2] = s[3], o[3] = s[0];
      any |= s[0] != 0;
    }
  return any;
}

// Bilinear, transparent black outside (the game's clamp-to-border), 0..1
void Sample(const Pic& p, float u, float v, float out[4]) {
  const float x = u * p.w - 0.5f, y = v * p.h - 0.5f;
  const int x0 = int(std::floor(x)), y0 = int(std::floor(y));
  const float fx = x - x0, fy = y - y0;
  for (int k = 0; k < 4; ++k) out[k] = 0;
  for (int j = 0; j < 2; ++j)
    for (int i = 0; i < 2; ++i) {
      const int sx = x0 + i, sy = y0 + j;
      if (sx < 0 || sy < 0 || sx >= p.w || sy >= p.h) continue;
      const float wgt = (i ? fx : 1 - fx) * (j ? fy : 1 - fy);
      const uint8_t* t = &p.rgba[(size_t(sy) * p.w + sx) * 4];
      for (int k = 0; k < 4; ++k) out[k] += wgt * t[k] / 255.0f;
    }
}

// The jersey pixel shader's lettering (ECE221FD, decoded): at the jersey's uv, the name (tf3)
// - straight: (1 - c195.xy - uv) * c195.zw; arched: around c196.xy, by angle and radius - and
// the two numbers (tf4): (uv - c197.xy) * c197.zw and (uv - c198.xy) * c198.zw, added together
// and laid over the jersey's colour by their alpha.
void Lettered(const Dressed& d, float u, float v, float out[4]) {
  const NbaJerseyLettering& l = d.lettering;
  float a[4], b[4], c[4];
  Sample(d.number, (u - l.c197[0]) * l.c197[2], (v - l.c197[1]) * l.c197[3], a);
  Sample(d.number, (u - l.c198[0]) * l.c198[2], (v - l.c198[1]) * l.c198[3], b);
  float nu, nv;
  if (!l.arched) {
    nu = (1 - l.c195[0] - u) * l.c195[2];
    nv = (1 - l.c195[1] - v) * l.c195[3];
  } else {
    const float du = u - l.c196[0], dv = v - l.c196[1];
    const float angle = std::atan2(du, std::fabs(dv));   // from the v axis, signed by du
    const float radius = std::sqrt(du * du + dv * dv) * (dv < 0 ? -1.0f : 1.0f);
    nu = 1 - ((l.c196[0] - l.c195[2]) + angle * std::fabs(l.c195[1] - l.c196[1])) / (l.c195[0] - l.c195[2]);
    nv = 1 - (radius + (l.c196[1] - l.c195[3])) / (l.c195[1] - l.c195[3]);
  }
  Sample(d.name, nu, nv, c);
  for (int k = 0; k < 4; ++k) out[k] = a[k] + b[k] + c[k];
}

// His jersey square of the atlas (512 x 512 at x0, y0) lettered, into d.jersey
void Letter(Dressed& d, const std::vector<uint8_t>& atlas, int x0, int y0) {
  constexpr int kSize = 512;
  d.jersey.assign(size_t(kSize) * kSize * 4, 0);
  for (int y = 0; y < kSize; ++y)
    for (int x = 0; x < kSize; ++x) {
      const uint8_t* j = &atlas[(size_t(y0 + y) * kAtlasW + x0 + x) * 4];
      float sum[3] = {};
      for (int s = 0; s < 4; ++s) {   // 2 x 2 samples a texel (the name is finer than the square)
        float o[4];
        Lettered(d, (x + 0.25f + 0.5f * (s & 1)) / kSize, (y + 0.25f + 0.5f * (s >> 1)) / kSize, o);
        const float alpha = std::clamp(o[3], 0.0f, 1.0f);
        for (int k = 0; k < 3; ++k) sum[k] += j[k] / 255.0f * (1 - alpha) + std::clamp(o[k], 0.0f, 1.0f) * alpha;
      }
      uint8_t* out = &d.jersey[(size_t(y) * kSize + x) * 4];
      for (int k = 0; k < 3; ++k) out[k] = uint8_t(std::lround(sum[k] / 4 * 255));
      out[3] = 255;
    }
}

// Finds his lettering, asks for its textures, and takes them when read (a step a call)
void LetterStep(Dressed& d, uint64_t now) {
  if (!d.have || !InPass() || d.letters == Dressed::kLettered || d.letters == Dressed::kNoLetters) return;
  if (d.letters == Dressed::kLook) {
    if (now - d.letter_at < 500) return;
    d.letter_at = now;
    for (const NbaJerseyLettering& l : NbaJerseyLetterings()) {
      if (!NbaPlayerSwapBodyAt(d.who, l.body_texture)) continue;
      const FetchInfo n = Fetch(l.name_fetch), m = Fetch(l.number_fetch);
      if (!n.ok || !m.ok) break;
      d.lettering = l;
      d.name_raw.clear();
      d.number_raw.clear();
      rex::graphics::RequestGpuMemoryRead(n.at, n.bytes);
      rex::graphics::RequestGpuMemoryRead(m.at, m.bytes);
      d.letters = Dressed::kAsked;
      return;
    }
    if (++d.letter_tries > 60) {
      d.letters = Dressed::kNoLetters;
      REXLOG_WARN("live render: no lettering found for {}", d.who);
    }
    return;
  }
  const FetchInfo n = Fetch(d.lettering.name_fetch), m = Fetch(d.lettering.number_fetch);
  if (d.name_raw.empty()) rex::graphics::TakeGpuMemoryRead(n.at, &d.name_raw);
  if (d.number_raw.empty()) rex::graphics::TakeGpuMemoryRead(m.at, &d.number_raw);
  if (d.name_raw.empty() || d.number_raw.empty()) {
    if (now - d.letter_at > 5000) d.letters = Dressed::kLook;   // not served: ask again
    return;
  }
  const bool name_ok = Untile(d.name_raw, n, &d.name), number_ok = Untile(d.number_raw, m, &d.number);
  d.name_raw.clear();
  d.number_raw.clear();
  // not drawn yet: again in a moment (a blank name, a few times - some are blank)
  if (!number_ok || (!name_ok && d.letter_tries < 6)) {
    d.letters = ++d.letter_tries > 60 ? Dressed::kNoLetters : Dressed::kLook;
    return;
  }
  d.letters = Dressed::kLettered;
  d.jersey.clear();
  g_atlas_dirty = true;
  REXLOG_INFO("live render: {}'s name ({}x{}{}) and number ({}x{}) read, {} name", d.who, n.w, n.h,
              name_ok ? "" : ", blank", m.w, m.h, d.lettering.arched ? "arched" : "straight");
}

// The face photo's skin: the median of its front cell's (column 2 of 4, top row) skin-ish pixels
// - opaque, not white, not dark.
bool SkinTone(const Pic& face, float out[3]) {
  if (face.rgba.empty()) return false;
  const int cw = face.w / 4, ch = face.h / 2;
  std::vector<uint8_t> ch3[3];
  for (int y = 0; y < ch; ++y)
    for (int x = 2 * cw; x < 3 * cw; ++x) {
      const uint8_t* p = &face.rgba[(size_t(y) * face.w + x) * 4];
      const int sum = p[0] + p[1] + p[2];
      if (p[3] > 200 && sum < 600 && sum > 120)
        for (int k = 0; k < 3; ++k) ch3[k].push_back(p[k]);
    }
  if (ch3[0].size() < 50) return false;
  for (int k = 0; k < 3; ++k) {
    std::nth_element(ch3[k].begin(), ch3[k].begin() + ch3[k].size() / 2, ch3[k].end());
    out[k] = ch3[k][ch3[k].size() / 2] / 255.0f;
  }
  return true;
}

// A picture into the atlas's (x, y, size x size) square, resampled nearest
void Blit(std::vector<uint8_t>& atlas, const Pic& p, int x0, int y0, int size) {
  if (p.rgba.empty()) return;
  for (int y = 0; y < size; ++y)
    for (int x = 0; x < size; ++x) {
      const int sx = x * p.w / size, sy = y * p.h / size;
      uint8_t* o = &atlas[(size_t(y0 + y) * kAtlasW + x0 + x) * 4];
      std::memcpy(o, &p.rgba[(size_t(sy) * p.w + sx) * 4], 4);
      o[3] = 255;
    }
}

// Who each skeleton is and what he wears; a picture at most per call (they take a moment to
// read), and the atlas made again when they're all in.
void Dress() {
  static uint64_t looked = 0;
  const uint64_t now = NbaNowMs();
  if (now - looked > 500) {
    looked = now;
    const auto players = NbaCameraPlayerList();
    std::vector<uint32_t> skels;
    for (const auto& pl : players) skels.push_back(NbaLiveSkeletonOf(pl.second));
    for (size_t pi = 0; pi < players.size(); ++pi) {
      const uint32_t skel = skels[pi];
      const std::string& name = players[pi].first;
      if (!skel) continue;
      int at = -1;
      for (int i = 0; i < kDressed; ++i)
        if (g_dressed[i].skeleton == skel) at = i;
      if (at >= 0 && g_dressed[at].who == name) continue;
      for (int i = 0; i < kDressed && at < 0; ++i)   // a free place: one no player on court has now
        if (!g_dressed[i].skeleton || std::find(skels.begin(), skels.end(), g_dressed[i].skeleton) == skels.end())
          at = i;
      if (at < 0) continue;
      g_dressed[at] = Dressed();
      g_dressed[at].skeleton = skel;
      g_dressed[at].who = name;
      g_atlas_dirty = true;
    }
  }
  static uint64_t asked = 0;
  for (Dressed& d : g_dressed) {
    if (!d.skeleton || d.have) continue;
    if (now - asked < 250) break;
    asked = now;
    if (NbaPlayerSwapKitOf(d.who, &d.kit)) {
      d.have = true;
      REXLOG_INFO("live render: {} (skeleton {:08X}) wears {}, {}; face {}; build {}", d.who, d.skeleton, d.kit.jersey,
                  d.kit.shoes, d.kit.face, d.kit.build.empty() ? "(not known)" : d.kit.build);
    }
  }
  for (Dressed& d : g_dressed) {
    if (!d.have) continue;
    for (const std::string* name : {&d.kit.jersey, &d.kit.shoes, &d.kit.face}) {
      if (name->empty() || g_pics.count(*name)) continue;
      Pic p;
      p.rgba = NbaPlayerSwapPicture(*name, &p.w, &p.h);
      if (p.rgba.empty()) {   // busy, or not there: try a few times, then go without
        static std::map<std::string, int> tries;
        if (++tries[*name] < 20) return;
        REXLOG_WARN("live render: no picture {}", *name);
      }
      g_pics[*name] = std::move(p);
      g_atlas_dirty = true;
      return;   // one a call
    }
    if (!d.skin_done) {
      d.skin_done = true;
      auto it = g_pics.find(d.kit.face);
      if (it != g_pics.end() && SkinTone(it->second, d.skin))
        REXLOG_INFO("live render: {}'s skin {:.2f} {:.2f} {:.2f}", d.who, d.skin[0], d.skin[1], d.skin[2]);
    }
  }
  for (Dressed& d : g_dressed) LetterStep(d, now);
  static bool first = true;   // in the pass, the white patch is needed before any kit
  if (InPass() && first) { first = false; g_atlas_dirty = true; }
  if (!g_atlas_dirty || (!g_drawer && !InPass())) return;
  g_atlas_dirty = false;
  std::vector<uint8_t> atlas(size_t(kAtlasW) * kAtlasH * 4, 0);
  for (int y = kAtlasH - 8; y < kAtlasH; ++y)
    std::memset(&atlas[(size_t(y) * kAtlasW + kAtlasW - 8) * 4], 255, 8 * 4);
  for (int i = 0; i < kDressed; ++i) {
    Dressed& d = g_dressed[i];
    if (!d.have) continue;
    auto jersey = g_pics.find(d.kit.jersey), shoes = g_pics.find(d.kit.shoes);
    if (jersey != g_pics.end()) {
      Blit(atlas, jersey->second, i * 512, 0, 512);
      if (d.letters == Dressed::kLettered && !jersey->second.rgba.empty()) {
        if (d.jersey.empty()) Letter(d, atlas, i * 512, 0);
        for (int y = 0; y < 512; ++y)
          std::memcpy(&atlas[(size_t(y) * kAtlasW + i * 512) * 4], &d.jersey[size_t(y) * 512 * 4], 512 * 4);
      }
    }
    if (shoes != g_pics.end()) Blit(atlas, shoes->second, i * 512, 512, 256);
  }
  // NBAJAM_LIVE_ATLAS_DUMP=file.ppm: the atlas each time it's made (to look at)
  static const std::string dump = NbaEnv("NBAJAM_LIVE_ATLAS_DUMP");
  if (!dump.empty())
    if (FILE* o = std::fopen(dump.c_str(), "wb")) {
      std::fprintf(o, "P6\n%d %d\n255\n", kAtlasW, kAtlasH);
      for (size_t i = 0; i < atlas.size(); i += 4) std::fwrite(&atlas[i], 1, 3, o);
      std::fclose(o);
    }
  if (InPass()) {
    auto texture = std::make_shared<rex::graphics::ExternalTexture>();
    texture->width = kAtlasW;
    texture->height = kAtlasH;
    texture->rgba = std::move(atlas);
    rex::graphics::SetExternalTexture(std::move(texture));
    return;
  }
  if (g_atlas) g_retired.emplace_back(now, std::move(g_atlas));
  g_atlas = g_drawer->CreateTexture(kAtlasW, kAtlasH, rex::ui::ImmediateTextureFilter::kLinear, false, atlas.data());
  g_retired.erase(std::remove_if(g_retired.begin(), g_retired.end(),
                                 [&](const auto& r) { return now - r.first > 3000; }),
                  g_retired.end());
}

bool Textured() { return InPass() || g_atlas != nullptr; }

int BuildOf(const std::string& geo) {   // the index's body geometry name -> Part::build
  return geo.rfind("THIN_", 0) == 0 ? 1 : geo.rfind("RIPPED_", 0) == 0 ? 2 : 0;
}

int DressedAt(uint32_t skeleton) {   // its place in the atlas, -1 = no kit (yet)
  for (int i = 0; i < kDressed; ++i)
    if (g_dressed[i].skeleton == skeleton && g_dressed[i].have) return i;
  return -1;
}

}  // namespace

void NbaLiveRenderSetDrawer(rex::ui::ImmediateDrawer* drawer) { g_drawer = drawer; }

void NbaLiveRenderSet(bool on) {
  g_on = on;
  if (!on) NbaLivePoseHide(false);
}

int NbaLiveRenderPassMode() {
  if (!g_on || !InPass() || !g_mesh_live) return 0;
  static const bool show_game = NbaEnvOn("NBAJAM_LIVE_RENDER_SHOW_GAME");
  return show_game || !g_hide_game ? 2 : 1;
}

static void MeshOff() {
  if (g_mesh_live.exchange(false)) rex::graphics::SetExternalMesh(nullptr);
}
void NbaLiveRenderHideGame(bool hide) { g_hide_game = hide; }
bool NbaLiveRenderHidesGame() { return g_hide_game; }
bool NbaLiveRenderOn() { return g_on; }

static void DrawPoses(const Seen& seen, ImU32 tint);
static const Seen& Back(int draws) { return g_seen[(g_seen_at - std::clamp(draws, 0, kSeen - 1) + kSeen) % kSeen]; }

void NbaLiveRenderDraw() {
  static const bool env = NbaEnvOn("NBAJAM_LIVE_RENDER");
  static bool env_done = false;
  if (env && !env_done) { env_done = true; g_on = true; }
  if (!g_on || !Load()) {
    NbaLivePoseHide(false);
    MeshOff();
    return;
  }
  // NBAJAM_LIVE_RENDER_SHOW_GAME=1 (tests): both, ours over the game's
  static const bool show_game = NbaEnvOn("NBAJAM_LIVE_RENDER_SHOW_GAME");
  // In the pass the backend leaves out the game's player draws; the overlay needs them hidden
  // by their sizes
  NbaLivePoseHide(g_hide_game && !show_game && !InPass());
  Dress();
  {   // the game as it is now - a new entry only when it has moved on (we draw far more often
      // than it updates), so "back" counts the game's updates
    static Seen now;
    now.ok = NbaLiveCamera(now.V, now.P);
    now.n = now.ok ? NbaLiveSkeletons(now.skels, 8) : 0;
    const Seen& last = g_seen[g_seen_at];
    bool moved = now.ok != last.ok || now.n != last.n || std::memcmp(now.V, last.V, sizeof(now.V)) != 0;
    for (int k = 0; k < now.n && !moved; ++k)
      moved = now.skels[k].skeleton != last.skels[k].skeleton ||
              std::memcmp(now.skels[k].p, last.skels[k].p, sizeof(float) * 3 * size_t(now.skels[k].joints)) != 0 ||
              std::memcmp(now.skels[k].q, last.skels[k].q, sizeof(float) * 4 * size_t(now.skels[k].joints)) != 0;
    if (moved) {
      g_seen_at = (g_seen_at + 1) % kSeen;
      g_seen[g_seen_at] = now;
    }
  }
  // NBAJAM_LIVE_RENDER_TRACE=1 (tests): how often a skeleton is torn (a joint further from its
  // hips than any body reaches), by how many draws back
  static const bool trace = NbaEnvOn("NBAJAM_LIVE_RENDER_TRACE");
  if (trace) {
    static uint64_t draws = 0, torn[kSeen] = {}, logged = 0;
    ++draws;
    for (int d = 0; d < kSeen; ++d) {
      const Seen& s = Back(d);
      bool bad = false;
      for (int k = 0; k < s.n && !bad; ++k)
        for (int j = 0; j < s.skels[k].joints && !bad; ++j) {
          const float *p = s.skels[k].p[j], *h = s.skels[k].p[0];
          const float dx = p[0] - h[0], dy = p[1] - h[1], dz = p[2] - h[2];
          bad = dx * dx + dy * dy + dz * dz > 10.0f * 10.0f;
        }
      if (bad) ++torn[d];
    }
    if (NbaNowMs() - logged > 5000) {
      logged = NbaNowMs();
      REXLOG_INFO("live render torn: {} draws; by draws back 0..9: {} {} {} {} {} {} {} {} {} {}", draws, torn[0], torn[1],
                  torn[2], torn[3], torn[4], torn[5], torn[6], torn[7], torn[8], torn[9]);
    }
  }
  // NBAJAM_LIVE_RENDER_COMPARE=1 (tests, with SHOW_GAME): several delays at once, see-through
  // tints - updates back 0 red, 1 orange, 2 green, 3 cyan; the one on the game's players is right
  static const bool compare = NbaEnvOn("NBAJAM_LIVE_RENDER_COMPARE");
  if (compare) {
    static const ImU32 kTint[4] = {IM_COL32(255, 40, 40, 100), IM_COL32(255, 150, 0, 100), IM_COL32(40, 255, 60, 100),
                                   IM_COL32(40, 220, 255, 100)};
    for (int i = 0; i < 4; ++i) DrawPoses(Back(i), kTint[i]);
    return;
  }
  // NBAJAM_LIVE_RENDER_DELAY=n (tests): game updates back to show, to line up with the picture
  // NBAJAM_LIVE_RENDER_NONE=1 (tests): the game's players hidden, ours not drawn - what's left
  static const bool none = NbaEnvOn("NBAJAM_LIVE_RENDER_NONE");
  if (none) {
    if (InPass()) {
      rex::graphics::SetExternalMesh(std::make_shared<rex::graphics::ExternalMesh>());
      g_mesh_live = true;
    }
    return;
  }
  static const std::string delay = NbaEnv("NBAJAM_LIVE_RENDER_DELAY");
  DrawPoses(Back(delay.empty() ? kDelay : std::atoi(delay.c_str())), 0);
}

// The players as one draw saw them; tint (not 0): one flat colour instead
static void DrawPoses(const Seen& seen, ImU32 tint) {
  if (!seen.ok || !seen.n) return;
  const float* V = seen.V;
  const float* P = seen.P;
  const NbaLiveSkeleton* skels = seen.skels;
  const int n = seen.n;
  // the camera's position: view = [R 0; t 1] (row-vector), eye = -t R^T
  float eye[3];
  for (int k = 0; k < 3; ++k) eye[k] = -(V[12] * V[k * 4] + V[13] * V[k * 4 + 1] + V[14] * V[k * 4 + 2]);
  // the game's picture: 16:9, letterboxed in the window
  const ImVec2 ds = ImGui::GetIO().DisplaySize;
  float gw = ds.x, gh = ds.y, gx = 0, gy = 0;
  if (gw / gh > 16.0f / 9.0f) { gw = gh * 16.0f / 9.0f; gx = (ds.x - gw) / 2; }
  else { gh = gw * 9.0f / 16.0f; gy = (ds.y - gh) / 2; }
  // light: a key from high on one side, a cool sky / warm floor fill, and a rim from behind
  float key[3] = {0.45f, 0.8f, 0.4f};
  { const float l = std::sqrt(key[0] * key[0] + key[1] * key[1] + key[2] * key[2]); for (float& c : key) c /= l; }
  static const float kAlbedo[4][3] = {{0.55f, 0.38f, 0.28f}, {0.85f, 0.85f, 0.88f}, {0.15f, 0.15f, 0.17f}, {0.6f, 0.6f, 0.6f}};
  static const float kJersey[2][3] = {{0.12f, 0.35f, 0.85f}, {0.9f, 0.9f, 0.92f}};
  g_out.clear();
  g_tris.clear();
  // textured from the atlas when it's there (vertex colours multiply it), else flat colours
  const bool textured = Textured();
  const bool in_pass = InPass() && !tint;
  static std::vector<uint32_t> all;   // in the pass: every triangle, the depth buffer sorts them
  all.clear();
  const ImVec2 white = textured ? ImVec2(kWhiteU, kWhiteV) : ImGui::GetFontTexUvWhitePixel();
  for (int s = 0; s < n; ++s) {
    const NbaLiveSkeleton& k = skels[s];
    const int which = k.joints == 61 ? 1 : 0;
    const int dressed = textured && !tint ? DressedAt(k.skeleton) : -1;
    Mat jm[61];
    for (int j = 0; j < k.joints; ++j) jm[j] = JointMatrix(k, j);
    // his build's body, jersey and shoes (average until his kit is known, or if the file lacks it)
    int build = dressed >= 0 ? BuildOf(g_dressed[dressed].kit.build) : 0;
    if (!g_have_build[build]) build = 0;
    for (const Part& part : g_parts) {
      if (part.build != build) continue;
      std::vector<Mat> bm(part.bones.size());
      for (size_t b = 0; b < part.bones.size(); ++b) {
        const int j = part.bones[b].joint[which];
        bm[b] = Mul(j >= 0 && j < k.joints ? jm[j] : jm[0], part.bones[b].inv);
      }
      float albedo[3];
      std::memcpy(albedo, kAlbedo[std::min<uint32_t>(part.role, 3)], sizeof(albedo));
      if (part.role == 1) std::memcpy(albedo, kJersey[s & 1], sizeof(albedo));   // no kit: alternate
      // his kit: the jersey and shoes' pictures (lit a little under white: the lighting goes over 1),
      // his skin tone on the white patch
      const bool pictured = dressed >= 0 && (part.role == 1 || part.role == 2);
      float u0 = 0, v0 = 0, us = 0;
      if (pictured) {
        for (float& a : albedo) a = 0.8f;
        u0 = dressed * 512.0f / kAtlasW;
        v0 = part.role == 1 ? 0.0f : 512.0f / kAtlasH;
        us = (part.role == 1 ? 512.0f : 256.0f);
      } else if (dressed >= 0 && part.role == 0) {
        std::memcpy(albedo, g_dressed[dressed].skin, sizeof(albedo));
      }      const uint32_t first = uint32_t(g_out.size());
      for (const Vertex& v : part.verts) {
        float p[3] = {0, 0, 0}, nr[3] = {0, 0, 0};
        for (int i = 0; i < 4; ++i) {
          const float w = v.w[i];
          if (w <= 0) continue;
          const Mat& m = bm[v.bone[i]];
          for (int r = 0; r < 3; ++r) {
            p[r] += w * (m.m[r][0] * v.pos[0] + m.m[r][1] * v.pos[1] + m.m[r][2] * v.pos[2] + m.m[r][3]);
            nr[r] += w * (m.m[r][0] * v.nrm[0] + m.m[r][1] * v.nrm[1] + m.m[r][2] * v.nrm[2]);
          }
        }
        const float nl = std::sqrt(nr[0] * nr[0] + nr[1] * nr[1] + nr[2] * nr[2]) + 1e-9f;
        for (float& c : nr) c /= nl;
        // clip = [p 1] * V * P
        float vv[4];
        for (int c = 0; c < 4; ++c) vv[c] = p[0] * V[c] + p[1] * V[4 + c] + p[2] * V[8 + c] + V[12 + c];
        float cl[4];
        for (int c = 0; c < 4; ++c) cl[c] = vv[0] * P[c] + vv[1] * P[4 + c] + vv[2] * P[8 + c] + vv[3] * P[12 + c];
        Out o;
        std::memcpy(o.clip, cl, sizeof(cl));
        o.uv = pictured ? ImVec2(u0 + Clamp01(v.uv[0]) * us / kAtlasW, v0 + Clamp01(v.uv[1]) * us / kAtlasH) : white;
        o.depth = cl[3];
        o.front = cl[3] > 0.05f;
        const float iw = o.front ? 1.0f / cl[3] : 0.0f;
        o.at = ImVec2(gx + (cl[0] * iw + 1) * 0.5f * gw, gy + (1 - cl[1] * iw) * 0.5f * gh);
        // lighting
        float to_eye[3] = {eye[0] - p[0], eye[1] - p[1], eye[2] - p[2]};
        const float te = std::sqrt(to_eye[0] * to_eye[0] + to_eye[1] * to_eye[1] + to_eye[2] * to_eye[2]) + 1e-9f;
        for (float& c : to_eye) c /= te;
        const float ndl = std::max(0.0f, nr[0] * key[0] + nr[1] * key[1] + nr[2] * key[2]);
        const float sky = 0.5f + 0.5f * nr[1];
        const float rim = std::pow(1.0f - Clamp01(nr[0] * to_eye[0] + nr[1] * to_eye[1] + nr[2] * to_eye[2]), 3.0f);
        // a soft highlight (Blinn) from the key
        float hv[3] = {key[0] + to_eye[0], key[1] + to_eye[1], key[2] + to_eye[2]};
        const float hl = std::sqrt(hv[0] * hv[0] + hv[1] * hv[1] + hv[2] * hv[2]) + 1e-9f;
        const float spec = std::pow(std::max(0.0f, (nr[0] * hv[0] + nr[1] * hv[1] + nr[2] * hv[2]) / hl), 24.0f) *
                           (part.role == 2 ? 0.5f : 0.18f);
        float rgb[3];
        const float fill_sky[3] = {0.32f, 0.36f, 0.45f}, fill_floor[3] = {0.30f, 0.22f, 0.14f};
        for (int c = 0; c < 3; ++c) {
          const float fill = fill_sky[c] * sky + fill_floor[c] * (1 - sky);
          rgb[c] = albedo[c] * (1.15f * ndl + fill) + spec + 0.35f * rim * (c == 2 ? 1.0f : 0.85f);
          rgb[c] = std::pow(Clamp01(rgb[c]), 1.0f / 1.1f);
        }
        // NBAJAM_LIVE_RENDER_ALPHA=0..255 (tests, with SHOW_GAME): ours see-through over the game's
        static const int alpha = [] { const std::string a = NbaEnv("NBAJAM_LIVE_RENDER_ALPHA"); return a.empty() ? 255 : std::clamp(std::atoi(a.c_str()), 0, 255); }();
        o.colour = tint ? tint : IM_COL32(int(rgb[0] * 255), int(rgb[1] * 255), int(rgb[2] * 255), alpha);
        g_out.push_back(o);
      }
      if (in_pass) {
        for (uint16_t t : part.tris) all.push_back(first + t);
        continue;
      }
      for (size_t t = 0; t + 2 < part.tris.size(); t += 3) {
        const uint32_t a = first + part.tris[t], b = first + part.tris[t + 1], c = first + part.tris[t + 2];
        const Out &A = g_out[a], &B = g_out[b], &C = g_out[c];
        if (!A.front || !B.front || !C.front) continue;
        if (g_cull) {
          const float area = (B.at.x - A.at.x) * (C.at.y - A.at.y) - (B.at.y - A.at.y) * (C.at.x - A.at.x);
          if (area >= 0) continue;   // facing away (winding measured on screen, y down)
        }
        g_tris.push_back({a, b, c, A.depth + B.depth + C.depth});
      }
    }
  }
  if (in_pass) {
    auto mesh = std::make_shared<rex::graphics::ExternalMesh>();
    mesh->vertices.resize(g_out.size());
    for (size_t i = 0; i < g_out.size(); ++i) {
      rex::graphics::ExternalVertex& v = mesh->vertices[i];
      std::memcpy(v.clip, g_out[i].clip, sizeof(v.clip));
      v.uv[0] = g_out[i].uv.x;
      v.uv[1] = g_out[i].uv.y;
      v.colour = g_out[i].colour;   // IM_COL32: red in the low byte, as the backend reads it
    }
    mesh->indices = all;
    rex::graphics::SetExternalMesh(std::move(mesh));
    g_mesh_live = true;
    static uint64_t logged = 0;
    if (NbaNowMs() - logged > 5000) {
      logged = NbaNowMs();
      REXLOG_INFO("live render: {} skeletons, {} triangles to the game's pass", n, all.size() / 3);
    }
    return;
  }
  std::sort(g_tris.begin(), g_tris.end(), [](const Tri& x, const Tri& y) { return x.depth > y.depth; });
  // Every vertex once, the sorted triangles as indices into them. ImGui's indices are 16-bit and
  // the renderer here doesn't take a vertex offset: past 65535 vertices in the list, triangles
  // land on the wrong vertices (giant smears from player to player) - so never go past it.
  ImDrawList* dl = ImGui::GetBackgroundDrawList();
  if (sizeof(ImDrawIdx) == 2 && size_t(dl->_VtxCurrentIdx) + g_out.size() >= 65536) {
    static bool warned = false;
    if (!warned) { warned = true; REXLOG_WARN("live render: too many vertices for one list - not drawn"); }
    return;
  }
  if (textured) dl->PushTextureID(reinterpret_cast<ImTextureID>(g_atlas.get()));
  dl->PrimReserve(int(g_tris.size() * 3), int(g_out.size()));
  const uint32_t base = dl->_VtxCurrentIdx;
  for (const Out& o : g_out) dl->PrimWriteVtx(o.at, o.uv, o.colour);
  for (const Tri& t : g_tris) {
    dl->PrimWriteIdx(ImDrawIdx(base + t.a));
    dl->PrimWriteIdx(ImDrawIdx(base + t.b));
    dl->PrimWriteIdx(ImDrawIdx(base + t.c));
  }
  if (textured) dl->PopTextureID();
  static uint64_t logged = 0;
  if (NbaNowMs() - logged > 5000) {
    logged = NbaNowMs();
    REXLOG_INFO("live render: {} skeletons, {} triangles drawn", n, g_tris.size());
  }
}

void NbaLiveRenderCullFlip() { g_cull = !g_cull; }
