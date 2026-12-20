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
#include "effects.h"
#include "host.h"
#include "live_pose.h"
#include "player_swap.h"
#include "settings.h"

#include <imgui.h>
#include <rex/graphics/draw_observer.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/ui/immediate_drawer.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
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
  uint32_t role = 3;   // 0 skin, 1 jersey, 2 shoes, 4 a character's own (its picture, its own head)
  int build = 0;       // 0 average, 1 thin, 2 ripped (by name: THIN_BODY, RIPPED_SHOES, ...)
  int character = -1;  // a character's (g_characters' index), or the game-like model's (-1)
  std::vector<Bone> bones;
  // a character's own skeleton (import_model.py "RIGB"): each bone's parent (-1 the root) and its
  // joint at rest. Empty: the game's bones as they are
  std::vector<int16_t> parent;
  std::vector<std::array<float, 3>> rest;
  std::vector<Vertex> verts;
  std::vector<uint16_t> tris;
};

std::vector<Part> g_parts;
bool g_have_build[3] = {};   // which builds the model file has (an old one: average only)
// Characters brought in (nbajam-ofe-tools import_model.py): files in a "characters" folder
// beside the game or the exe. Their parts go into g_parts too (Part::character), each with its
// one picture; the F10 PLAYER page picks one per player.
struct Character {
  std::string name;
  int w = 0, h = 0;
  std::vector<uint8_t> tex;
  int nw = 0, nh = 0;          // its normal map (alpha: shine), if it has one
  std::vector<uint8_t> bumps;
};
std::vector<Character> g_characters;
std::mutex g_choice_lock;
std::map<std::string, std::string> g_choice;   // player ("*": everyone) -> character name ("" the game's)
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
constexpr int kSeen = 32;   // (the afterimages reach back up to 1 + 8 x 3)
Seen g_seen[kSeen];
int g_seen_at = 0;

// What the game's player draw needs to pose the scene's bodies again (NbaLiveRenderAtPlayers):
// the scene as made, and where each skeleton's bones are in it
struct Repose {
  uint32_t skeleton;
  int joints;
  std::vector<std::pair<size_t, uint32_t>> parts;   // the model's part, its first matrix
};
std::mutex g_repose_lock;
std::shared_ptr<const rex::graphics::ExternalScene> g_repose_base;
std::vector<Repose> g_repose;
float g_repose_vp[16];

template <typename T>
bool Get(std::ifstream& f, T* v, size_t n = 1) {
  return bool(f.read(reinterpret_cast<char*>(v), std::streamsize(sizeof(T) * n)));
}

// One LMDL file's parts into g_parts (character: -1 the stock model, else g_characters' index),
// and its picture if it has one. False if it isn't one.
bool LoadFile(const std::filesystem::path& path, int character, Character* pic) {
  std::ifstream f(path, std::ios::binary);
  char magic[4];
  uint32_t version = 0, parts = 0;
  if (!f || !Get(f, magic, 4) || std::memcmp(magic, "LMDL", 4) != 0 || !Get(f, &version) || version != 1 ||
      !Get(f, &parts) || parts > 16)
    return false;
  std::vector<Part> got;
  for (uint32_t i = 0; i < parts; ++i) {
    Part p;
    char name[32];
    uint32_t nb, nv, nt;
    if (!Get(f, name, 32) || !Get(f, &p.role) || !Get(f, &nb) || !Get(f, &nv) || !Get(f, &nt) || nb > 255 ||
        nv > 65535 || nt > 65535)
      return false;
    p.name.assign(name, strnlen(name, 32));
    p.build = p.name.rfind("THIN_", 0) == 0 ? 1 : p.name.rfind("RIPPED_", 0) == 0 ? 2 : 0;
    p.character = character;
    if (character >= 0) p.build = 0;
    p.bones.resize(nb);
    for (Bone& b : p.bones)
      if (!Get(f, b.joint, 2) || !Get(f, b.inv, 16)) return false;
    p.verts.resize(nv);
    for (Vertex& v : p.verts)
      if (!Get(f, v.pos, 3) || !Get(f, v.nrm, 3) || !Get(f, v.uv, 2) || !Get(f, v.bone, 4) || !Get(f, v.w, 4))
        return false;
    p.tris.resize(size_t(nt) * 3);
    if (!Get(f, p.tris.data(), p.tris.size())) return false;
    for (uint16_t t : p.tris)
      if (t >= nv) return false;
    for (const Vertex& v : p.verts)
      for (int k = 0; k < 4; ++k)
        if (v.bone[k] >= nb) return false;
    REXLOG_INFO("live render: {} - {} vertices, {} triangles, {} bones", p.name, nv, nt, nb);
    got.push_back(std::move(p));
  }
  // after the parts, a character's: "TEXR" u32 w, h, RGBA (its picture), "NRMR" u32 w, h, RGBA
  // (its normal map, alpha its shine), "RIGB" u32 bones, per bone i16 parent, f32 joint[3]
  char tag[4];
  while (pic && Get(f, tag, 4)) {
    uint32_t tw = 0, th = 0;
    if (std::memcmp(tag, "TEXR", 4) == 0 || std::memcmp(tag, "NRMR", 4) == 0) {
      const bool normals = tag[0] == 'N';
      if (!Get(f, &tw) || !Get(f, &th) || tw > 1024 || th > 1024) break;
      std::vector<uint8_t>& px = normals ? pic->bumps : pic->tex;
      px.resize(size_t(tw) * th * 4);
      if (!Get(f, px.data(), px.size())) { px.clear(); break; }
      (normals ? pic->nw : pic->w) = int(tw);
      (normals ? pic->nh : pic->h) = int(th);
    } else if (std::memcmp(tag, "RIGB", 4) == 0) {
      uint32_t nb = 0;
      if (!Get(f, &nb) || nb > 255) break;
      std::vector<int16_t> parent(nb);
      std::vector<std::array<float, 3>> rest(nb);
      bool ok = true;
      for (uint32_t b = 0; b < nb && ok; ++b)
        ok = Get(f, &parent[b]) && Get(f, rest[b].data(), 3) && parent[b] < int16_t(b);
      if (!ok) break;
      for (Part& p : got)
        if (p.bones.size() == nb) { p.parent = parent; p.rest = rest; }
    } else {
      break;
    }
  }
  if (pic && pic->tex.empty()) pic->bumps.clear();
  for (Part& p : got) g_parts.push_back(std::move(p));
  return true;
}

bool Load() {
  if (g_loaded || g_load_failed) return g_loaded;
  std::filesystem::path path = NbaPathFromUtf8(NbaEnv("NBAJAM_LIVE_MODEL"));
  if (path.empty()) path = NbaExeDir() / "live_model.bin";
  if (!LoadFile(path, -1, nullptr)) {
    REXLOG_ERROR("live render: no model at {}", path.string());
    g_parts.clear();
    g_load_failed = true;
    return false;
  }
  for (const Part& p : g_parts) g_have_build[p.build] = true;
  // the characters: the game folder's, then the exe's (the first of a name wins), 16 at most
  std::vector<std::filesystem::path> dirs;
  const std::string root = REXCVAR_GET(game_data_root);
  if (!root.empty()) dirs.push_back(NbaPathFromUtf8(root) / "characters");
  dirs.push_back(NbaExeDir() / "characters");
  for (const auto& dir : dirs) {
    std::error_code ec;
    std::vector<std::filesystem::path> files;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec))
      if (e.path().extension() == ".bin") files.push_back(e.path());
    std::sort(files.begin(), files.end());
    for (const auto& file : files) {
      if (g_characters.size() >= 16) break;
      Character c;
      c.name = file.stem().string();
      if (std::any_of(g_characters.begin(), g_characters.end(), [&](const Character& o) { return o.name == c.name; }))
        continue;
      if (!LoadFile(file, int(g_characters.size()), &c)) {
        REXLOG_WARN("live render: {} isn't a character file", file.string());
        continue;
      }
      REXLOG_INFO("live render: character {} ({}x{} picture)", c.name, c.w, c.h);
      g_characters.push_back(std::move(c));
    }
  }
  g_loaded = true;
  return true;
}

// The character a player on court is (g_characters' index), -1 the game's own
int CharacterOf(const std::string& who) {
  // NBAJAM_CHARACTER (tests, launchers): "Name" for everyone, or "*=Name,player=Name,..." -
  // under what the panel chose
  static const std::map<std::string, std::string> env = [] {
    std::map<std::string, std::string> m;
    std::string v = NbaEnv("NBAJAM_CHARACTER");
    size_t at = 0;
    while (at <= v.size() && !v.empty()) {
      const size_t end = std::min(v.find(',', at), v.size());
      const std::string item = v.substr(at, end - at);
      const size_t eq = item.find('=');
      if (eq == std::string::npos) m["*"] = item;
      else m[item.substr(0, eq)] = item.substr(eq + 1);
      at = end + 1;
    }
    return m;
  }();
  std::string name;
  {
    std::lock_guard<std::mutex> g(g_choice_lock);
    for (const std::map<std::string, std::string>* m : {static_cast<const std::map<std::string, std::string>*>(&g_choice), &env}) {
      auto it = m->find(who);
      if (it == m->end()) it = m->find("*");
      if (it != m->end()) { name = it->second; break; }
    }
  }
  if (name.empty()) return -1;
  for (size_t i = 0; i < g_characters.size(); ++i)
    if (g_characters[i].name == name) return int(i);
  return -1;
}

// Whether a part is drawn for a player: his character's parts, else his build's game-like ones
bool Wanted(const Part& part, int build, int character) {
  if (part.role == 3) return false;
  return character >= 0 ? part.character == character : part.character < 0 && part.build == build;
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

float g_char_size = 1.15f;   // characters grown about the floor (F10 PLAYER > Characters)

// The arms of a character: his hands go where the game's hands are (the game puts the ball
// there), whatever his size or arm length - a two-bone reach from his shoulder, the elbow kept
// bending the way it was. Joints in both live skeletons: arm 36/56, forearm 34/54, hand 17/37.
namespace {
using V3 = std::array<float, 3>;
V3 Sub(const V3& a, const V3& b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
float Dot(const V3& a, const V3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
float Len(const V3& a) { return std::sqrt(Dot(a, a)); }
V3 Scale(const V3& a, float f) { return {a[0] * f, a[1] * f, a[2] * f}; }
V3 Add(const V3& a, const V3& b) { return {a[0] + b[0], a[1] + b[1], a[2] + b[2]}; }
V3 Cross(const V3& a, const V3& b) {
  return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}
// the turn taking direction u onto v (both unit), as a 3x3
void TurnBetween(const V3& u, const V3& v, float R[3][3]) {
  const V3 c = Cross(u, v);
  const float d = Dot(u, v), s = Len(c);
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) R[i][j] = i == j ? 1.0f : 0.0f;
  if (s < 1e-6f) return;   // (same way; the opposite never comes up in a reach)
  const V3 a = Scale(c, 1.0f / s);
  const float K[3][3] = {{0, -a[2], a[1]}, {a[2], 0, -a[0]}, {-a[1], a[0], 0}};
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) {
      float kk = 0;
      for (int m = 0; m < 3; ++m) kk += K[i][m] * K[m][j];
      R[i][j] += s * K[i][j] + (1 - d) * kk;
    }
}
// turn bone b's matrix by R and put its joint (rest r) at p
void Reseat(Mat& m, const float R[3][3], const float* r, const V3& p) {
  Mat o = m;
  for (int i = 0; i < 3; ++i)
    for (int c = 0; c < 3; ++c) o.m[i][c] = R[i][0] * m.m[0][c] + R[i][1] * m.m[1][c] + R[i][2] * m.m[2][c];
  for (int i = 0; i < 3; ++i) o.m[i][3] = p[i] - (o.m[i][0] * r[0] + o.m[i][1] * r[1] + o.m[i][2] * r[2]);
  m = o;
}
void Move(Mat& m, const V3& d) {
  for (int i = 0; i < 3; ++i) m.m[i][3] += d[i];
}
}  // namespace

void ReachHands(const Part& part, const Mat* jm, int joints, int which, std::vector<V3>& at, Mat* out) {
  const int n = int(part.bones.size());
  auto find = [&](int j) {
    for (int b = 0; b < n; ++b)
      if (part.bones[size_t(b)].joint[which] == j) return b;
    return -1;
  };
  static const int kArm[2][3] = {{36, 34, 17}, {56, 54, 37}};
  for (const auto& side : kArm) {
    if (side[2] >= joints) continue;
    const int u = find(side[0]), f = find(side[1]), h = find(side[2]);
    if (u < 0 || f < 0 || h < 0) continue;
    const V3 S = at[size_t(u)], E = at[size_t(f)], W = at[size_t(h)];
    const V3 T = {jm[side[2]].m[0][3], jm[side[2]].m[1][3], jm[side[2]].m[2][3]};
    const float a = Len(Sub(E, S)), b = Len(Sub(W, E));
    V3 to = Sub(T, S);
    float d = Len(to);
    if (a < 1e-4f || b < 1e-4f || d < 1e-4f) continue;
    const V3 dir = Scale(to, 1.0f / d);
    d = std::min(std::max(d, std::fabs(a - b) + 1e-3f), (a + b) * 0.999f);
    // the elbow: in the plane it bends in now
    V3 side_v = Sub(Sub(E, S), Scale(dir, Dot(Sub(E, S), dir)));
    float sl = Len(side_v);
    if (sl < 1e-4f) {
      side_v = Cross(dir, V3{0, 1, 0});
      sl = Len(side_v);
      if (sl < 1e-4f) continue;
    }
    side_v = Scale(side_v, 1.0f / sl);
    const float x = (a * a - b * b + d * d) / (2 * d);
    const float hgt = std::sqrt(std::max(0.0f, a * a - x * x));
    const V3 E2 = Add(Add(S, Scale(dir, x)), Scale(side_v, hgt));
    const V3 W2 = Add(S, Scale(dir, d));
    float R1[3][3], R2[3][3];
    TurnBetween(Scale(Sub(E, S), 1.0f / a), Scale(Sub(E2, S), 1.0f / a), R1);
    TurnBetween(Scale(Sub(W, E), 1.0f / b), Scale(Sub(W2, E2), 1.0f / b), R2);
    Reseat(out[u], R1, part.rest[size_t(u)].data(), S);
    Reseat(out[f], R2, part.rest[size_t(f)].data(), E2);
    // the hand keeps its turn (the game's); it and everything on it (fingers) move with the wrist
    const V3 dw = Sub(W2, W);
    std::vector<bool> on(size_t(n), false);
    on[size_t(h)] = true;
    for (int c = h + 1; c < n; ++c) {
      const int pa = part.parent[size_t(c)];
      if (pa >= 0 && on[size_t(pa)]) on[size_t(c)] = true;
    }
    for (int c = 0; c < n; ++c)
      if (on[size_t(c)]) {
        Move(out[c], dw);
        at[size_t(c)] = Add(at[size_t(c)], dw);
      }
    at[size_t(f)] = E2;
  }
}

// A part's skin matrices from the skeleton's joint matrices. A character with its own skeleton
// keeps its proportions: each of its bones turns as the game turns the matching one, but from the
// character's own joints, placed down its own bones from the hips (grown by g_char_size about
// the floor, y 0). Others: the game's bones as they are.
void PartMatrices(const Part& part, const Mat* jm, int joints, int which, Mat* out) {
  const size_t n = part.bones.size();
  for (size_t b = 0; b < n; ++b) {
    const int j = part.bones[b].joint[which];
    out[b] = Mul(j >= 0 && j < joints ? jm[j] : jm[0], part.bones[b].inv);
  }
  if (part.parent.size() != n || n == 0) return;
  const float k = part.character >= 0 ? g_char_size : 1.0f;
  std::vector<std::array<float, 3>> at(n);
  std::vector<Mat> turn(out, out + n);
  for (size_t b = 0; b < n; ++b) {
    const float* r = part.rest[b].data();
    const int pa = part.parent[b];
    float p[3];
    for (int i = 0; i < 3; ++i) {
      if (pa < 0) {
        p[i] = turn[b].m[i][0] * r[0] + turn[b].m[i][1] * r[1] + turn[b].m[i][2] * r[2] + turn[b].m[i][3];
      } else {
        const float* q = part.rest[pa].data();
        p[i] = at[pa][i] + k * (turn[pa].m[i][0] * (r[0] - q[0]) + turn[pa].m[i][1] * (r[1] - q[1]) +
                                turn[pa].m[i][2] * (r[2] - q[2]));
      }
    }
    if (pa < 0) p[1] *= k;
    at[b] = {p[0], p[1], p[2]};
    for (int i = 0; i < 3; ++i) {
      for (int c = 0; c < 3; ++c) out[b].m[i][c] = turn[b].m[i][c] * k;
      out[b].m[i][3] = p[i] - (out[b].m[i][0] * r[0] + out[b].m[i][1] * r[1] + out[b].m[i][2] * r[2]);
    }
  }
  if (part.character >= 0) ReachHands(part, jm, joints, which, at, out);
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
// (player_swap reads and decodes them) into one atlas: a 512-wide column per player - his
// jersey (y 0), his body tinted as the game tints it (y 512; in the pass), his shoes (y 1024,
// 256 square) - then a row of the game's matcaps (y 1536; in the pass), and a white patch for
// skin in the corner.
constexpr int kAtlasW = 2048, kAtlasH = 7424, kDressed = 4;   // (below 2048: the street court's)
// the players' characters' pictures, by his place (g_dressed): x, y, size (the last is smaller:
// the white patch is in the atlas' bottom right corner)
constexpr int kCharSlot[kDressed][3] = {{0, 3328, 1024}, {1024, 3328, 1024}, {0, 4352, 1024}, {1024, 4352, 512}};
constexpr int kCharNormalsY = 2048;   // each character's normal map: his slot, this much lower
constexpr int kJerseyY = 0, kBodyY = 512, kShoesY = 1024;
constexpr float kWhiteU = (kAtlasW - 4.0f) / kAtlasW, kWhiteV = (kAtlasH - 4.0f) / kAtlasH;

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
  int stat_id = -1;    // his HUD slot (for the effect events: on fire)
  NbaPlayerKit kit;
  float skin[3] = {0.55f, 0.38f, 0.28f};
  bool skin_done = false;
  // his name and number as the game lettered them (draw_hook.h; in the pass only - the
  // textures are read from the GPU's memory)
  enum { kLook, kAsked, kLettered, kNoLetters } letters = kLook;
  int letter_tries = 0;
  uint64_t letter_at = 0;
  NbaPlayerPartDraw lettering;   // his jersey draw (its name/number textures and placement)
  // his draws (draw_hook.h), found by his body texture's address
  uint32_t body_texture = 0;
  uint64_t body_looked = 0;
  // the game's tints, baked into his pictures: the body mask's three colours (body pixel shader
  // c199..c201, saturated) and the shoes' (lerp to picture * c198 by c197.x)
  float body_tint[3][3] = {};
  float shoe_tint[4] = {};
  bool tints = false;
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
  const NbaPlayerPartDraw& l = d.lettering;
  const float *c195 = l.Ps(195), *c196 = l.Ps(196), *c197 = l.Ps(197), *c198 = l.Ps(198);
  float a[4], b[4], c[4];
  Sample(d.number, (u - c197[0]) * c197[2], (v - c197[1]) * c197[3], a);
  Sample(d.number, (u - c198[0]) * c198[2], (v - c198[1]) * c198[3], b);
  float nu, nv;
  if (!(l.ps_bools & 2)) {   // b129: arched
    nu = (1 - c195[0] - u) * c195[2];
    nv = (1 - c195[1] - v) * c195[3];
  } else {
    const float du = u - c196[0], dv = v - c196[1];
    const float angle = std::atan2(du, std::fabs(dv));   // from the v axis, signed by du
    const float radius = std::sqrt(du * du + dv * dv) * (dv < 0 ? -1.0f : 1.0f);
    nu = 1 - ((c196[0] - c195[2]) + angle * std::fabs(c195[1] - c196[1])) / (c195[0] - c195[2]);
    nv = 1 - (radius + (c196[1] - c195[3])) / (c195[1] - c195[3]);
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

// The game's draws this frame (draw_hook.h), by body texture - taken once a Dress()
std::map<uint32_t, NbaPlayerDraws> g_draws;

const NbaPlayerDraws* DrawsOf(const Dressed& d) {
  if (!d.body_texture) return nullptr;
  auto it = g_draws.find(d.body_texture);
  return it != g_draws.end() ? &it->second : nullptr;
}

// Whose draws are his: the ones with his body texture (asked of player_swap now and then); and
// the tints the game gives his pictures, when they change
void MatchDraws(Dressed& d, uint64_t now) {
  if (!d.have) return;
  if (!d.body_texture && now - d.body_looked > 500) {
    d.body_looked = now;
    for (const auto& [at, draws] : g_draws)
      if (NbaPlayerSwapBodyAt(d.who, at)) {
        d.body_texture = at;
        REXLOG_INFO("live render: {}'s draws have body texture {:08X}", d.who, at);
        break;
      }
  }
  const NbaPlayerDraws* draws = DrawsOf(d);
  if (!draws || !draws->part[1].seen || !draws->part[2].seen) return;
  float body[3][3], shoe[4];
  for (int c = 0; c < 3; ++c)
    for (int k = 0; k < 3; ++k) body[c][k] = std::clamp(draws->part[1].Ps(199 + c)[k], 0.0f, 1.0f);
  for (int k = 0; k < 3; ++k) shoe[k] = draws->part[2].Ps(198)[k];
  shoe[3] = draws->part[2].Ps(197)[0];
  if (!d.tints || std::memcmp(body, d.body_tint, sizeof(body)) != 0 || std::memcmp(shoe, d.shoe_tint, sizeof(shoe)) != 0) {
    std::memcpy(d.body_tint, body, sizeof(body));
    std::memcpy(d.shoe_tint, shoe, sizeof(shoe));
    if (!d.tints) {
      REXLOG_INFO("live render: {}'s body tints {:.2f} {:.2f} {:.2f} / {:.2f} {:.2f} {:.2f} / {:.2f} {:.2f} {:.2f}", d.who,
                  body[0][0], body[0][1], body[0][2], body[1][0], body[1][1], body[1][2], body[2][0], body[2][1], body[2][2]);
      const NbaPlayerPartDraw& b = draws->part[1];
      auto v = [](const float* f) { return fmt::format("{:.3f} {:.3f} {:.3f} {:.3f}", f[0], f[1], f[2], f[3]); };
      REXLOG_INFO("live render: body draw: normal c200 {} c201 {} c202 {}; lights c197 {} c198 {}; colours c193 {} "
                  "c194 {}; c255 {}; flash c195 {} c196 {}",
                  v(b.Vs(200)), v(b.Vs(201)), v(b.Vs(202)), v(b.Ps(197)), v(b.Ps(198)), v(b.Ps(193)), v(b.Ps(194)),
                  v(b.ps255), v(b.Ps(195)), v(b.Ps(196)));
    }
    d.tints = true;
    g_atlas_dirty = true;
  }
}

// The matcaps (each part's tf2: a lit sphere by the normal in the lights' space), read once
// from the GPU and kept in the atlas's matcap row, by address
struct Matcap {
  int slot = -1;
  bool asked = false, done = false;
  Pic pic;
};
std::map<uint32_t, Matcap> g_matcaps;

// ---- the show (NbaLiveFx): smoke and lasers in the game's pass
//
// Smoke: soft puffs from the floor up to a height, drifting along the court and turning slowly -
// lying flat near the floor (so they don't cut into it), facing the camera higher up. The picture
// is made here: four 128-square puffs of fractal noise, the noise in the alpha, fading to the edges.
// Lasers: beams from rigs high around the court to spots on the floor that sweep about, added
// to what's there (a glow); a beam picture (a bright core in a soft glow) and a round spot.
constexpr int kSmokeX = 1536, kSmokeY = 1536, kSmokeSize = 128;
constexpr int kBeamX = 1792, kBeamY = 1536, kSpotX = 1856, kSpotY = 1536, kGlowSize = 64;
std::mutex g_fx_lock;
NbaLiveFx g_fx;

float Hash2(int x, int y, int seed) {
  uint32_t h = uint32_t(x) * 374761393u + uint32_t(y) * 668265263u + uint32_t(seed) * 2246822519u;
  h = (h ^ (h >> 13)) * 1274126177u;
  return float((h ^ (h >> 16)) & 0xFFFF) / 65535.0f;
}
float ValueNoise(float x, float y, int seed) {
  const int x0 = int(std::floor(x)), y0 = int(std::floor(y));
  float fx = x - x0, fy = y - y0;
  fx = fx * fx * (3 - 2 * fx);
  fy = fy * fy * (3 - 2 * fy);
  const float a = Hash2(x0, y0, seed), b = Hash2(x0 + 1, y0, seed), c = Hash2(x0, y0 + 1, seed), d = Hash2(x0 + 1, y0 + 1, seed);
  return a + (b - a) * fx + (c - a) * fy + (a - b - c + d) * fx * fy;
}
void SmokeInto(std::vector<uint8_t>& atlas) {
  for (int v = 0; v < 4; ++v) {
    const int x0 = kSmokeX + (v & 1) * kSmokeSize, y0 = kSmokeY + (v >> 1) * kSmokeSize;
    for (int y = 0; y < kSmokeSize; ++y)
      for (int x = 0; x < kSmokeSize; ++x) {
        const float u = (x + 0.5f) / kSmokeSize * 2 - 1, w = (y + 0.5f) / kSmokeSize * 2 - 1;
        float n = 0, amp = 0.5f, f = 3.0f;
        for (int o = 0; o < 5; ++o, amp *= 0.5f, f *= 2.0f) n += amp * ValueNoise(u * f + 17, w * f + 31, v * 7 + o);
        const float r = std::sqrt(u * u + w * w);
        float edge = Clamp01(1 - r);
        edge = edge * edge * (3 - 2 * edge);
        const float a = Clamp01((n - 0.25f) * 1.8f) * edge;
        uint8_t* o = &atlas[(size_t(y0 + y) * kAtlasW + x0 + x) * 4];
        const uint8_t grey = uint8_t(std::lround(215 + 40 * n));   // a little shading in the puff
        o[0] = o[1] = o[2] = grey;
        o[3] = uint8_t(std::lround(a * 255));
      }
  }
  // the beam: across (x) a core and a glow; along (y, source to floor) fading in from the rig
  for (int y = 0; y < kGlowSize; ++y)
    for (int x = 0; x < kGlowSize; ++x) {
      const float u = (x + 0.5f) / kGlowSize * 2 - 1, v = (y + 0.5f) / kGlowSize;
      const float across = std::exp(-u * u * 60) + 0.35f * std::exp(-u * u * 6);
      const float along = Clamp01(v / 0.08f);
      uint8_t* o = &atlas[(size_t(kBeamY + y) * kAtlasW + kBeamX + x) * 4];
      o[0] = o[1] = o[2] = 255;
      o[3] = uint8_t(std::lround(Clamp01(across * Clamp01(1 - std::abs(u)) * along) * 255));
    }
  // the spot: round, a bright middle
  for (int y = 0; y < kGlowSize; ++y)
    for (int x = 0; x < kGlowSize; ++x) {
      const float u = (x + 0.5f) / kGlowSize * 2 - 1, w = (y + 0.5f) / kGlowSize * 2 - 1, r2 = u * u + w * w;
      const float a = (std::exp(-r2 * 12) + 0.4f * std::exp(-r2 * 3)) * Clamp01(1 - std::sqrt(r2));
      uint8_t* o = &atlas[(size_t(kSpotY + y) * kAtlasW + kSpotX + x) * 4];
      o[0] = o[1] = o[2] = 255;
      o[3] = uint8_t(std::lround(Clamp01(a) * 255));
    }
}

// ---- the street court (NbaLiveFx::street): the game's arena and people gone (draw_hook), a
// backdrop round the eye (half a panorama on a cylinder, far off - it moves with the camera, as a
// sky does), a wire fence on the far side and the ends, with posts. Its pictures are in court.bin
// (tools/make_court_assets.ps1), beside the executable or at NBAJAM_COURT_ASSETS.
constexpr int kBackdropY = 2048, kBackdropW = 2048, kBackdropH = 704;
constexpr int kAsphaltX = 0, kAsphaltY = 2752, kAsphaltSize = 256;
constexpr int kFenceX = 512, kFenceY = 2752, kFenceSize = 128;
constexpr int kChainX = 640, kChainY = 2752, kChainW = 32, kChainH = 128;
constexpr int kBlobX = 672, kBlobY = 2752, kBlobSize = 64;
struct CourtPics {
  bool tried = false;
  Pic backdrop, fence, asphalt, chain, blob;
};
CourtPics g_court;
std::atomic<bool> g_street{false};
// whether the street court has its own floor (asked from the GPU thread: set once the pictures
// are loaded, on the UI thread)
std::atomic<bool> g_own_floor{false};

void CourtLoad() {
  if (g_court.tried) return;
  g_court.tried = true;
  std::filesystem::path path = NbaPathFromUtf8(NbaEnv("NBAJAM_COURT_ASSETS"));
  if (path.empty()) path = NbaExeDir() / "court.bin";
  std::ifstream f(path, std::ios::binary);
  char magic[4];
  uint32_t n = 0;
  if (!f || !f.read(magic, 4) || std::memcmp(magic, "NJCT", 4) != 0 || !f.read(reinterpret_cast<char*>(&n), 4)) {
    REXLOG_WARN("live render: no street court pictures at {}", path.string());
    return;
  }
  for (uint32_t i = 0; i < n && i < 16; ++i) {
    char name[17] = {};
    uint32_t wh[2] = {};
    if (!f.read(name, 16) || !f.read(reinterpret_cast<char*>(wh), 8) || wh[0] > 4096 || wh[1] > 4096) break;
    Pic p;
    p.w = int(wh[0]);
    p.h = int(wh[1]);
    p.rgba.resize(size_t(p.w) * p.h * 4);
    if (!f.read(reinterpret_cast<char*>(p.rgba.data()), std::streamsize(p.rgba.size()))) break;
    const std::string s = name;
    if (s == "backdrop" && p.w == kBackdropW && p.h == kBackdropH) g_court.backdrop = std::move(p);
    else if (s == "fence" && p.w == kFenceSize && p.h == kFenceSize) g_court.fence = std::move(p);
    else if (s == "asphalt" && p.w == kAsphaltSize && p.h == kAsphaltSize) g_court.asphalt = std::move(p);
    else if (s == "chain" && p.w == kChainW && p.h == kChainH) g_court.chain = std::move(p);
    else if (s == "blob" && p.w == kBlobSize && p.h == kBlobSize) g_court.blob = std::move(p);
  }
  REXLOG_INFO("live render: street court pictures from {} (backdrop {}, fence {}, asphalt {}, chain {})",
              path.string(), !g_court.backdrop.rgba.empty(), !g_court.fence.rgba.empty(),
              !g_court.asphalt.rgba.empty(), !g_court.chain.rgba.empty());
  g_own_floor = !NbaEnvOn("NBAJAM_COURT_KEEP_FLOOR") && !g_court.asphalt.rgba.empty();
}
void CopyPic(std::vector<uint8_t>& atlas, const Pic& p, int x0, int y0) {
  for (int y = 0; y < p.h && !p.rgba.empty(); ++y)
    std::memcpy(&atlas[(size_t(y0 + y) * kAtlasW + x0) * 4], &p.rgba[size_t(y) * p.w * 4], size_t(p.w) * 4);
}
// ---- the skies made here (NbaLiveFx::sky 2..5), in the backdrop's place in the atlas: the sky
// (seamless across, so it repeats round the eye; its horizon kSkyHorizon rows down, the ground's
// haze below), a sun or moon (blended over the sky), and a skyline strip (mountains, a city: its
// foot on the horizon, blended over the sun). Drawn flat on the screen behind everything, at the
// horizon our court's floor runs to (SkyScene).
constexpr int kSkyX = 0, kSkyY = 2048, kSkyW = 1536, kSkyH = 576, kSkyHorizon = 440;
constexpr int kRidgeX = 0, kRidgeY = 2624, kRidgeW = 1536, kRidgeH = 128;
constexpr int kSunX = 1536, kSunY = 2048, kSunSize = 512;
// the grid's and the neon lines' glow: across (x) a core and a glow, the same all along
constexpr int kLineX = 1920, kLineY = 1536;
struct SkyPics {
  int sky = -1;
  Pic sky_pic, sun, ridge;
  bool has_sun = false, has_ridge = false;
};
SkyPics g_sky_pics;

float Smooth01(float e0, float e1, float x) {
  const float t = Clamp01((x - e0) / (e1 - e0));
  return t * t * (3 - 2 * t);
}
void Mix3(float* o, const float* a, const float* b, float t) {
  for (int k = 0; k < 3; ++k) o[k] = a[k] + (b[k] - a[k]) * t;
}
void PutPx(Pic& p, int x, int y, const float c[3], float a) {
  uint8_t* o = &p.rgba[(size_t(y) * p.w + x) * 4];
  for (int k = 0; k < 3; ++k) o[k] = uint8_t(std::lround(Clamp01(c[k]) * 255));
  o[3] = uint8_t(std::lround(Clamp01(a) * 255));
}
void AddPx(Pic& p, int x, int y, const float c[3], float amount) {
  x = ((x % p.w) + p.w) % p.w;   // across: round the seam
  if (y < 0 || y >= p.h) return;
  uint8_t* o = &p.rgba[(size_t(y) * p.w + x) * 4];
  for (int k = 0; k < 3; ++k) o[k] = uint8_t(std::min(255L, o[k] + std::lround(Clamp01(c[k] * amount) * 255)));
}
// noise that repeats every `period` across (for the seamless sky)
float WrapNoise(float x, float y, int period, int seed) {
  const int x0 = int(std::floor(x)), y0 = int(std::floor(y));
  float fx = x - x0, fy = y - y0;
  fx = fx * fx * (3 - 2 * fx);
  fy = fy * fy * (3 - 2 * fy);
  auto h = [&](int i, int j) { return Hash2(((i % period) + period) % period, j, seed); };
  const float a = h(x0, y0), b = h(x0 + 1, y0), c = h(x0, y0 + 1), d = h(x0 + 1, y0 + 1);
  return a + (b - a) * fx + (c - a) * fy + (a - b - c + d) * fx * fy;
}

void MakeSky(int sky, SkyPics& out) {
  out.sky = sky;
  out.sky_pic.w = kSkyW; out.sky_pic.h = kSkyH; out.sky_pic.rgba.assign(size_t(kSkyW) * kSkyH * 4, 255);
  out.sun.w = out.sun.h = kSunSize; out.sun.rgba.assign(size_t(kSunSize) * kSunSize * 4, 0);
  out.ridge.w = kRidgeW; out.ridge.h = kRidgeH; out.ridge.rgba.assign(size_t(kRidgeW) * kRidgeH * 4, 0);
  out.has_sun = sky == 2 || sky == 3 || sky == 4;
  out.has_ridge = sky == 2 || sky == 3;
  // the sky: colours from the top down to the horizon, then the ground's, by sky
  struct Stop { float at; float c[3]; };
  std::vector<Stop> up, down;
  float glow[3] = {0, 0, 0};   // the horizon's
  int stars = 0;
  switch (sky) {
    case 2:   // synthwave sunset: navy to purple to magenta to orange at the horizon
      up = {{0.0f, {0.02f, 0.01f, 0.09f}}, {0.45f, {0.16f, 0.03f, 0.30f}}, {0.78f, {0.62f, 0.10f, 0.50f}},
            {1.0f, {1.0f, 0.42f, 0.34f}}};
      down = {{0.0f, {0.30f, 0.04f, 0.30f}}, {0.25f, {0.07f, 0.01f, 0.12f}}, {1.0f, {0.02f, 0.0f, 0.05f}}};
      glow[0] = 1.0f; glow[1] = 0.3f; glow[2] = 0.7f;
      stars = 260;
      break;
    case 3:   // night city: deep blue to violet near the lights
      up = {{0.0f, {0.01f, 0.02f, 0.07f}}, {0.6f, {0.05f, 0.06f, 0.20f}}, {1.0f, {0.30f, 0.12f, 0.38f}}};
      down = {{0.0f, {0.10f, 0.05f, 0.18f}}, {0.3f, {0.03f, 0.02f, 0.08f}}, {1.0f, {0.01f, 0.01f, 0.03f}}};
      glow[0] = 0.5f; glow[1] = 0.3f; glow[2] = 1.0f;
      stars = 120;
      break;
    case 4:   // starfield: black-blue, a nebula
      up = {{0.0f, {0.0f, 0.0f, 0.02f}}, {0.7f, {0.01f, 0.02f, 0.06f}}, {1.0f, {0.05f, 0.06f, 0.16f}}};
      down = {{0.0f, {0.03f, 0.03f, 0.10f}}, {0.3f, {0.01f, 0.01f, 0.03f}}, {1.0f, {0.0f, 0.0f, 0.01f}}};
      glow[0] = 0.3f; glow[1] = 0.5f; glow[2] = 1.0f;
      stars = 1400;
      break;
    default:   // plain dark: nearly black, a faint purple glow on the horizon
      up = {{0.0f, {0.0f, 0.0f, 0.01f}}, {0.8f, {0.02f, 0.01f, 0.05f}}, {1.0f, {0.10f, 0.03f, 0.16f}}};
      down = {{0.0f, {0.06f, 0.02f, 0.10f}}, {0.3f, {0.01f, 0.0f, 0.03f}}, {1.0f, {0.0f, 0.0f, 0.01f}}};
      glow[0] = 0.6f; glow[1] = 0.2f; glow[2] = 0.8f;
      break;
  }
  auto ramp = [](const std::vector<Stop>& st, float t, float* c) {
    for (size_t i = 1; i < st.size(); ++i)
      if (t <= st[i].at || i + 1 == st.size()) {
        Mix3(c, st[i - 1].c, st[i].c, Clamp01((t - st[i - 1].at) / std::max(1e-4f, st[i].at - st[i - 1].at)));
        return;
      }
  };
  for (int y = 0; y < kSkyH; ++y)
    for (int x = 0; x < kSkyW; ++x) {
      float c[3];
      if (y < kSkyHorizon) {
        ramp(up, float(y) / kSkyHorizon, c);
        if (sky == 4) {   // the nebula: two colours of soft noise in a band
          const float u = float(x) / kSkyW * 8, v = float(y) / kSkyHorizon * 4;
          float n = 0, amp = 0.5f, f = 1;
          for (int o = 0; o < 5; ++o, amp *= 0.5f, f *= 2) n += amp * WrapNoise(u * f, v * f, 8 * int(f), 11 + o);
          const float band = Smooth01(0.5f, 0.0f, std::abs(float(y) / kSkyHorizon - 0.35f - 0.1f * std::sin(u * 0.785f)));
          const float a = Clamp01((n - 0.45f) * 2.5f) * band;
          const float c1[3] = {0.45f, 0.1f, 0.6f}, c2[3] = {0.1f, 0.5f, 0.7f};
          float neb[3];
          Mix3(neb, c1, c2, WrapNoise(u * 2, v * 2, 16, 99));
          for (int k = 0; k < 3; ++k) c[k] += neb[k] * a * 0.7f;
        }
      } else {
        ramp(down, float(y - kSkyHorizon) / (kSkyH - kSkyHorizon), c);
      }
      // the horizon's glow, both ways from it
      const float d = std::abs(float(y - kSkyHorizon));
      const float g = std::exp(-d / 6) * 0.9f + std::exp(-d / 40) * 0.25f;
      for (int k = 0; k < 3; ++k) c[k] += glow[k] * g;
      PutPx(out.sky_pic, x, y, c, 1);
    }
  for (int i = 0; i < stars; ++i) {   // stars: fewer and fainter toward the horizon
    const int x = int(Hash2(i, 1, 5) * kSkyW), y = int(std::pow(Hash2(i, 2, 5), 1.6f) * kSkyHorizon * 0.92f);
    const float b = (0.35f + 0.65f * Hash2(i, 3, 5)) * (1 - float(y) / kSkyHorizon);
    const float white[3] = {0.9f + 0.1f * Hash2(i, 4, 5), 0.9f, 1.0f};
    AddPx(out.sky_pic, x, y, white, b);
    if (Hash2(i, 6, 5) > 0.85f) {   // a few bigger ones
      AddPx(out.sky_pic, x + 1, y, white, b * 0.5f);
      AddPx(out.sky_pic, x - 1, y, white, b * 0.5f);
      AddPx(out.sky_pic, x, y + 1, white, b * 0.5f);
      AddPx(out.sky_pic, x, y - 1, white, b * 0.5f);
    }
  }
  // the sun / moon / planet: a disc in a soft halo
  if (out.has_sun) {
    const float R = kSunSize * 0.36f, cx = kSunSize / 2.0f, cy = kSunSize / 2.0f;
    for (int y = 0; y < kSunSize; ++y)
      for (int x = 0; x < kSunSize; ++x) {
        const float dx = x + 0.5f - cx, dy = y + 0.5f - cy, r = std::sqrt(dx * dx + dy * dy);
        const float t = Clamp01((dy + R) / (2 * R));   // 0 the top .. 1 the bottom
        float c[3] = {0, 0, 0}, a = 0, halo_c[3] = {0, 0, 0};
        float halo = 0;
        if (sky == 2) {   // the synthwave sun: yellow to pink, cut by bands thicker toward its foot
          const float top[3] = {1.0f, 0.93f, 0.35f}, bottom[3] = {1.0f, 0.18f, 0.55f};
          Mix3(c, top, bottom, t);
          a = Smooth01(R + 1.0f, R - 1.0f, r);
          if (t > 0.45f) {
            const float band = (t - 0.45f) / 0.55f;   // 0 .. 1 down the lower part
            const float period = 0.11f, phase = std::fmod((t - 0.45f), period) / period;
            if (phase < 0.15f + 0.45f * band) a = 0;
          }
          halo_c[0] = 1.0f; halo_c[1] = 0.3f; halo_c[2] = 0.6f;
          halo = 0.55f * std::exp(-std::max(0.0f, r - R) / (R * 0.18f));
        } else if (sky == 3) {   // the moon: pale, a few darker seas
          const float pale[3] = {0.92f, 0.92f, 1.0f};
          std::memcpy(c, pale, sizeof(c));
          const float sea = Clamp01((ValueNoise(x / 40.0f, y / 40.0f, 3) - 0.55f) * 3);
          for (float& k : c) k *= 1 - 0.25f * sea;
          a = Smooth01(R * 0.62f + 1, R * 0.62f - 1, r);
          halo_c[0] = 0.6f; halo_c[1] = 0.65f; halo_c[2] = 1.0f;
          halo = 0.35f * std::exp(-std::max(0.0f, r - R * 0.62f) / (R * 0.25f));
        } else {   // the planet: blue to violet, lit from one side, a thin atmosphere
          const float lit = Clamp01(0.25f + 0.9f * (-dx - dy * 0.5f) / R);
          const float c1[3] = {0.15f, 0.35f, 0.85f}, c2[3] = {0.5f, 0.15f, 0.7f};
          Mix3(c, c1, c2, Clamp01(ValueNoise(x / 30.0f, y / 10.0f, 7)));
          for (float& k : c) k *= 0.2f + 0.8f * lit;
          a = Smooth01(R * 0.8f + 1, R * 0.8f - 1, r);
          halo_c[0] = 0.4f; halo_c[1] = 0.7f; halo_c[2] = 1.0f;
          halo = 0.6f * std::exp(-std::abs(r - R * 0.8f) / (R * 0.05f));
        }
        // the halo under the disc, blended as one picture: colour by how much is disc
        const float aa = a + halo * (1 - a);
        float o[3];
        for (int k = 0; k < 3; ++k) o[k] = aa > 0 ? (c[k] * a + halo_c[k] * halo * (1 - a)) / aa : 0;
        PutPx(out.sun, x, y, o, aa);
      }
  }
  // the skyline: mountains (synthwave) or a city (night city), its foot the strip's last row
  if (out.has_ridge) {
    std::vector<float> top(kRidgeW, float(kRidgeH));   // rows from the top where it starts
    std::vector<int> building(kRidgeW, -1);
    if (sky == 2) {
      for (int x = 0; x < kRidgeW; ++x) {
        const float u = float(x) / kRidgeW * 6.2832f;
        float h = 0.35f + 0.22f * std::sin(u * 3 + 1) + 0.15f * std::sin(u * 7 + 2) + 0.08f * std::sin(u * 17 + 0.5f) +
                  0.05f * std::sin(u * 31);
        top[size_t(x)] = kRidgeH * (1 - Clamp01(h) * 0.85f);
      }
    } else {
      int x = 0, id = 0;
      while (x < kRidgeW) {
        const int w = 14 + int(Hash2(id, 1, 9) * 40);
        const float h = 0.15f + 0.8f * std::pow(Hash2(id, 2, 9), 1.5f);
        for (int i = x; i < std::min(kRidgeW, x + w); ++i) { top[size_t(i)] = kRidgeH * (1 - h); building[size_t(i)] = id; }
        x += w + int(Hash2(id, 3, 9) * 4);
        ++id;
      }
    }
    for (int y = 0; y < kRidgeH; ++y)
      for (int x = 0; x < kRidgeW; ++x) {
        const float t = top[size_t(x)];
        if (y + 0.5f < t - 2.5f) continue;
        float c[3], a = 1;
        if (sky == 2) {
          // dark violet rock; a hot pink edge on the ridge, and wire lines down its slopes
          const float rock[3] = {0.07f, 0.01f, 0.13f}, edge[3] = {1.0f, 0.25f, 0.8f};
          const float e = std::exp(-std::abs(y + 0.5f - t) / 1.2f);
          const float wire = (x % 48 < 2) ? 0.35f * Clamp01((y - t) / 30) : 0;
          Mix3(c, rock, edge, Clamp01(e + wire));
          a = Clamp01(t - (y + 0.5f) < 0 ? 1 : 1 - (t - (y + 0.5f)) / 2.5f) ;
          if (y + 0.5f < t) a = e;   // only the glow above the edge
        } else {
          // dark buildings, a lit window here and there, a neon line on some roofs
          const int id = building[size_t(x)];
          const float wall[3] = {0.02f, 0.02f, 0.05f};
          std::memcpy(c, wall, sizeof(c));
          if (id < 0) continue;
          if (y + 0.5f < t) {   // a roof line's glow
            if (Hash2(id, 4, 9) < 0.35f) {
              const float neon[3] = {Hash2(id, 5, 9) < 0.5f ? 1.0f : 0.2f, 0.3f, 1.0f};
              std::memcpy(c, neon, sizeof(c));
              a = std::exp(-(t - (y + 0.5f)) / 1.0f);
            } else {
              continue;
            }
          } else if ((x % 4) < 2 && (y % 5) < 2 && y > t + 3 && Hash2(x / 4, y / 5, id + 17) < 0.28f) {
            const float lit[3] = {1.0f, 0.85f, 0.5f}, cyan[3] = {0.4f, 0.9f, 1.0f};
            std::memcpy(c, Hash2(id, 6, 9) < 0.3f ? cyan : lit, sizeof(c));
            for (float& k : c) k *= 0.6f + 0.4f * Hash2(x, y, 3);
          }
        }
        PutPx(out.ridge, x, y, c, a);
      }
  }
}

void LineGlowInto(std::vector<uint8_t>& atlas) {
  for (int y = 0; y < kGlowSize; ++y)
    for (int x = 0; x < kGlowSize; ++x) {
      const float u = (x + 0.5f) / kGlowSize * 2 - 1;
      const float a = (std::exp(-u * u * 90) + 0.45f * std::exp(-u * u * 9)) * Clamp01(1 - std::abs(u));
      uint8_t* o = &atlas[(size_t(kLineY + y) * kAtlasW + kLineX + x) * 4];
      o[0] = o[1] = o[2] = 255;
      o[3] = uint8_t(std::lround(Clamp01(a) * 255));
    }
}

void CourtInto(std::vector<uint8_t>& atlas) {
  CourtLoad();
  LineGlowInto(atlas);
  const int sky = NbaLiveSkyOf(NbaLiveRenderFx());
  if (sky != 1) {   // a sky made here in the backdrop's place
    if (g_sky_pics.sky != sky) MakeSky(sky, g_sky_pics);
    CopyPic(atlas, g_sky_pics.sky_pic, kSkyX, kSkyY);
    CopyPic(atlas, g_sky_pics.ridge, kRidgeX, kRidgeY);
    CopyPic(atlas, g_sky_pics.sun, kSunX, kSunY);
  } else {
    CopyPic(atlas, g_court.backdrop, 0, kBackdropY);
  }
  CopyPic(atlas, g_court.asphalt, kAsphaltX, kAsphaltY);
  CopyPic(atlas, g_court.fence, kFenceX, kFenceY);
  CopyPic(atlas, g_court.chain, kChainX, kChainY);
  CopyPic(atlas, g_court.blob, kBlobX, kBlobY);
}
// The street court's floor: its own (asphalt, painted lines) unless NBAJAM_COURT_KEEP_FLOOR=1
// (tests: the game's floor under the painted lines, to line them up)

struct Puff {
  float x, z, h, size, turn, spin, vx, vz, alpha, phase;   // h: 0 the floor .. 1 the top
  int variant;
};
std::vector<Puff> g_puffs;
constexpr int kMaxPuffs = 600;
constexpr float kPuffZ = 27;   // to just past the sidelines (25): not in front of the boards beyond

// The court: hoops at x = +-39.9, floor y = 0; the lines about x +-47, z +-25
void PuffsStep(float dt, float speed) {
  if (g_puffs.empty()) {
    for (int i = 0; i < kMaxPuffs; ++i) {
      Puff p;
      p.x = -56 + 112 * Hash2(i, 1, 99);
      p.z = -kPuffZ + 2 * kPuffZ * Hash2(i, 2, 99);
      p.h = std::pow(Hash2(i, 3, 99), 1.6f);   // more near the floor
      p.size = 7 + 8 * Hash2(i, 4, 99);
      p.turn = 6.2832f * Hash2(i, 5, 99);
      p.spin = (Hash2(i, 6, 99) - 0.5f) * 0.12f;
      p.vx = 0.8f + 1.2f * Hash2(i, 7, 99);
      p.vz = (Hash2(i, 8, 99) - 0.5f) * 0.6f;
      p.alpha = 0.22f + 0.2f * Hash2(i, 10, 99);
      p.phase = 6.2832f * Hash2(i, 11, 99);
      p.variant = i & 3;
      g_puffs.push_back(p);
    }
  }
  for (Puff& p : g_puffs) {
    p.x += p.vx * dt * speed;
    p.z += p.vz * dt * speed;
    p.turn += p.spin * dt * speed;
    p.phase += 0.35f * dt * speed;
    if (p.x > 56) p.x -= 112;
    if (p.z > kPuffZ) p.z -= 2 * kPuffZ;
    if (p.z < -kPuffZ) p.z += 2 * kPuffZ;
  }
}

// The light's colour (g_fx; NBAJAM_LIVE_LIGHT=r,g,b[,rim] for tests): the matcaps are tinted by
// it in the atlas, the rim lights in each look
float g_light_baked[3] = {1, 1, 1};   // what the atlas's matcaps have
constexpr int kMatcapRow = 1536, kMatcapStep = 128, kMatcapSize = 64, kMatcaps = 8;

void MatcapStep() {
  for (const auto& [at, draws] : g_draws)
    for (const NbaPlayerPartDraw& p : draws.part) {
      if (!p.seen) continue;
      const FetchInfo f = Fetch(p.fetch[2]);
      if (!f.ok || f.w != kMatcapSize || f.h != kMatcapSize) continue;
      Matcap& m = g_matcaps[f.at];
      if (m.slot < 0) m.slot = std::min<int>(int(g_matcaps.size()) - 1, kMatcaps - 1);
      if (!m.asked) {
        m.asked = true;
        rex::graphics::RequestGpuMemoryRead(f.at, f.bytes);
      } else if (!m.done) {
        std::vector<uint8_t> raw;
        if (rex::graphics::TakeGpuMemoryRead(f.at, &raw)) {
          m.done = Untile(raw, f, &m.pic);
          if (!m.done) m.asked = false;   // blank: again
          else {
            g_atlas_dirty = true;
            REXLOG_INFO("live render: matcap {:08X} read (slot {})", f.at, m.slot);
          }
        }
      }
    }
}
int MatcapSlot(const NbaPlayerPartDraw& p) {
  auto it = g_matcaps.find(Fetch(p.fetch[2]).at);
  return it != g_matcaps.end() && it->second.done ? it->second.slot : -1;
}

// Finds his lettering, asks for its textures, and takes them when read (a step a call)
void LetterStep(Dressed& d, uint64_t now) {
  if (!d.have || !InPass() || d.letters == Dressed::kLettered || d.letters == Dressed::kNoLetters) return;
  if (d.letters == Dressed::kLook) {
    if (now - d.letter_at < 500) return;
    d.letter_at = now;
    if (const NbaPlayerDraws* draws = DrawsOf(d); draws && draws->part[0].seen) {
      const FetchInfo n = Fetch(draws->part[0].fetch[3]), m = Fetch(draws->part[0].fetch[4]);
      if (n.ok && m.ok) {
        d.lettering = draws->part[0];
        d.name_raw.clear();
        d.number_raw.clear();
        rex::graphics::RequestGpuMemoryRead(n.at, n.bytes);
        rex::graphics::RequestGpuMemoryRead(m.at, m.bytes);
        d.letters = Dressed::kAsked;
        return;
      }
    }
    if (++d.letter_tries > 60) {
      d.letters = Dressed::kNoLetters;
      REXLOG_WARN("live render: no lettering found for {}", d.who);
    }
    return;
  }
  const FetchInfo n = Fetch(d.lettering.fetch[3]), m = Fetch(d.lettering.fetch[4]);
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
              name_ok ? "" : ", blank", m.w, m.h, (d.lettering.ps_bools & 2) ? "arched" : "straight");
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

// A picture into the atlas's (x, y, size x size) square, resampled nearest; opaque unless
// keep_alpha (the matcaps: theirs is the lights' mask)
void Blit(std::vector<uint8_t>& atlas, const Pic& p, int x0, int y0, int size, bool keep_alpha = false) {
  if (p.rgba.empty()) return;
  for (int y = 0; y < size; ++y)
    for (int x = 0; x < size; ++x) {
      const int sx = x * p.w / size, sy = y * p.h / size;
      uint8_t* o = &atlas[(size_t(y0 + y) * kAtlasW + x0 + x) * 4];
      std::memcpy(o, &p.rgba[(size_t(sy) * p.w + sx) * 4], 4);
      if (!keep_alpha) o[3] = 255;
    }
}

// A picture into the atlas as the game's shaders colour it (before lighting), resampled nearest:
// the body - a mask: lerp(T.rgb, T.r C0 + T.g C1 + T.b C2, T.a), C = the three tints (body pixel
// shader 9C0D8EA6); the shoes - lerp(T, T * c198, c197.x) (1BD7C786). Untinted until known.
void BlitTinted(std::vector<uint8_t>& atlas, const Pic& p, int x0, int y0, int size, const Dressed& d, bool body) {
  if (p.rgba.empty()) return;
  for (int y = 0; y < size; ++y)
    for (int x = 0; x < size; ++x) {
      const int sx = x * p.w / size, sy = y * p.h / size;
      const uint8_t* s = &p.rgba[(size_t(sy) * p.w + sx) * 4];
      float t[4];
      for (int k = 0; k < 4; ++k) t[k] = s[k] / 255.0f;
      float out[3] = {t[0], t[1], t[2]};
      if (d.tints) {
        for (int k = 0; k < 3; ++k) {
          if (body) {
            const float tinted = t[0] * d.body_tint[0][k] + t[1] * d.body_tint[1][k] + t[2] * d.body_tint[2][k];
            out[k] = t[k] + (tinted - t[k]) * t[3];
          } else {
            out[k] = t[k] + (t[k] * d.shoe_tint[k] - t[k]) * d.shoe_tint[3];
          }
        }
      }
      uint8_t* o = &atlas[(size_t(y0 + y) * kAtlasW + x0 + x) * 4];
      for (int k = 0; k < 3; ++k) o[k] = uint8_t(std::lround(Clamp01(out[k]) * 255));
      o[3] = 255;
    }
}

// Who each skeleton is and what he wears; a picture at most per call (they take a moment to
// read), and the atlas made again when they're all in.
void Dress() {
  static uint64_t looked = 0;
  const uint64_t now = NbaNowMs();
  if (InPass()) {
    g_draws.clear();
    for (NbaPlayerDraws& d : NbaPlayerDrawsSeen()) g_draws[d.body_texture] = std::move(d);
  }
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
    for (Dressed& d : g_dressed)   // their HUD slots (a swap can't move them, but ask till known)
      if (d.skeleton && d.stat_id < 0) {
        const int id = NbaPlayerSwapStatIdOf(d.who);
        if (id >= 0) d.stat_id = id;
      }
  }
  // one asked at a time, in turn: one the swap can't place mustn't keep the rest waiting
  static uint64_t asked = 0;
  static int ask_next = 0;
  for (int n = 0; n < kDressed && now - asked >= 250; ++n) {
    Dressed& d = g_dressed[ask_next];
    ask_next = (ask_next + 1) % kDressed;
    if (!d.skeleton || d.have) continue;
    asked = now;
    if (NbaPlayerSwapKitOf(d.who, &d.kit)) {
      d.have = true;
      REXLOG_INFO("live render: {} (skeleton {:08X}) wears {}, {}; face {}; build {}", d.who, d.skeleton, d.kit.jersey,
                  d.kit.shoes, d.kit.face, d.kit.build.empty() ? "(not known)" : d.kit.build);
    }
  }
  for (Dressed& d : g_dressed) {
    if (!d.have) continue;
    for (const std::string* name : {&d.kit.jersey, &d.kit.shoes, &d.kit.face, &d.kit.body}) {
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
  if (InPass()) {
    // a new light colour: the matcaps again (at most every 150 ms while it's being dragged)
    static uint64_t relit = 0;
    const NbaLiveFx fx = NbaLiveRenderFx();
    const bool changed = std::memcmp(fx.light, g_light_baked, sizeof(fx.light)) != 0;
    if (changed && now - relit > 150) {
      relit = now;
      g_atlas_dirty = true;
    }
    for (Dressed& d : g_dressed) MatchDraws(d, now);
    for (Dressed& d : g_dressed) LetterStep(d, now);
    MatcapStep();
  }
  {   // a player's character picture goes in when he is matched to his place and whenever his
      // choice changes (F10), which no kit or light change marks
    static int drawn[kDressed] = {-2, -2, -2, -2};
    for (int i = 0; i < kDressed; ++i) {
      const int c = g_dressed[i].skeleton ? CharacterOf(g_dressed[i].who) : -1;
      if (c != drawn[i]) { drawn[i] = c; g_atlas_dirty = true; }
    }
  }
  static bool first = true;   // in the pass, the white patch is needed before any kit
  if (InPass() && first) { first = false; g_atlas_dirty = true; }
  if (!g_atlas_dirty || (!g_drawer && !InPass())) return;
  g_atlas_dirty = false;
  std::vector<uint8_t> atlas(size_t(kAtlasW) * kAtlasH * 4, 0);
  for (int y = kAtlasH - 8; y < kAtlasH; ++y)
    std::memset(&atlas[(size_t(y) * kAtlasW + kAtlasW - 8) * 4], 255, 8 * 4);
  for (int i = 0; i < kDressed; ++i) {   // each player's character's picture, fitted to his place
    const int c = g_dressed[i].skeleton ? CharacterOf(g_dressed[i].who) : -1;
    if (c < 0 || g_characters[c].tex.empty()) continue;
    const Character& ch = g_characters[c];
    const int x0 = kCharSlot[i][0], y0 = kCharSlot[i][1], size = kCharSlot[i][2];
    for (int y = 0; y < size; ++y)
      for (int x = 0; x < size; ++x) {
        const int sx = x * ch.w / size, sy = y * ch.h / size;
        std::memcpy(&atlas[(size_t(y0 + y) * kAtlasW + x0 + x) * 4], &ch.tex[(size_t(sy) * ch.w + sx) * 4], 4);
      }
    if (!ch.bumps.empty())
      for (int y = 0; y < size; ++y)
        for (int x = 0; x < size; ++x) {
          const int sx = x * ch.nw / size, sy = y * ch.nh / size;
          std::memcpy(&atlas[(size_t(y0 + kCharNormalsY + y) * kAtlasW + x0 + x) * 4],
                      &ch.bumps[(size_t(sy) * ch.nw + sx) * 4], 4);
        }
  }
  for (int i = 0; i < kDressed; ++i) {
    Dressed& d = g_dressed[i];
    if (!d.have) continue;
    auto jersey = g_pics.find(d.kit.jersey), shoes = g_pics.find(d.kit.shoes), body = g_pics.find(d.kit.body);
    if (jersey != g_pics.end()) {
      Blit(atlas, jersey->second, i * 512, kJerseyY, 512);
      if (d.letters == Dressed::kLettered && !jersey->second.rgba.empty()) {
        if (d.jersey.empty()) Letter(d, atlas, i * 512, kJerseyY);
        for (int y = 0; y < 512; ++y)
          std::memcpy(&atlas[(size_t(kJerseyY + y) * kAtlasW + i * 512) * 4], &d.jersey[size_t(y) * 512 * 4], 512 * 4);
      }
    }
    // the shoes, and in the pass the body, as the game's pixel shaders tint them
    if (shoes != g_pics.end()) BlitTinted(atlas, shoes->second, i * 512, kShoesY, 256, d, false);
    if (InPass() && body != g_pics.end()) BlitTinted(atlas, body->second, i * 512, kBodyY, 512, d, true);
  }
  std::memcpy(g_light_baked, NbaLiveRenderFx().light, sizeof(g_light_baked));
  if (InPass()) SmokeInto(atlas);
  if (InPass()) CourtInto(atlas);
  for (const auto& [at, m] : g_matcaps) {
    if (!m.done) continue;
    const int x0 = m.slot * kMatcapStep;
    Blit(atlas, m.pic, x0, kMatcapRow, kMatcapSize, true);
    // The matcap is the main light, multiplied into the kit's colours: only a touch of the light's
    // colour there (all of it turns everything not that colour dark), the rest is in the rim lights
    constexpr float kMain = 0.2f;
    for (int y = 0; y < kMatcapSize; ++y)
      for (int x = 0; x < kMatcapSize; ++x) {
        uint8_t* o = &atlas[(size_t(kMatcapRow + y) * kAtlasW + x0 + x) * 4];
        for (int k = 0; k < 3; ++k) o[k] = uint8_t(std::lround(o[k] * (1 - kMain + kMain * g_light_baked[k])));
      }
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

// Until every player on court is dressed (his kit found: the first second or two of a match, as
// "tonight's matchup" shows them) ours aren't drawn and the game's stay
std::atomic<bool> g_all_dressed{false};
// The game's photo heads go only when every player on court is a character (a head can't be
// told from another's yet): with some game players about, the characters wear the photo too.
bool NbaLiveRenderOwnHeads() {
  if (!g_loaded || g_characters.empty()) return false;
  int on = 0;
  for (const Dressed& d : g_dressed) {
    if (!d.skeleton) continue;
    if (CharacterOf(d.who) < 0) return false;
    ++on;
  }
  return on > 0;
}

int NbaLiveRenderPassMode() {
  if (!g_on || !InPass() || !g_mesh_live) return 0;
  static const bool show_game = NbaEnvOn("NBAJAM_LIVE_RENDER_SHOW_GAME");
  return show_game || !g_hide_game || !g_all_dressed ? 2 : 1;
}

static void MeshOff() {
  {
    std::lock_guard<std::mutex> g(g_repose_lock);
    g_repose_base.reset();
  }
  if (g_mesh_live.exchange(false)) rex::graphics::SetExternalScene(nullptr);
}
void NbaLiveRenderHideGame(bool hide) { g_hide_game = hide; }
// The show's settings. For tests: NBAJAM_LIVE_LIGHT=r,g,b[,rim]; NBAJAM_LIVE_SMOKE=0 (none) or a
// thickness; NBAJAM_LIVE_LASERS=0 (none) or how many - the starting values.
NbaLiveFx NbaLiveRenderFx() {
  static const bool env = [] {
    NbaLiveFx fx;
    const std::string light = NbaEnv("NBAJAM_LIVE_LIGHT"), smoke = NbaEnv("NBAJAM_LIVE_SMOKE"),
                      lasers = NbaEnv("NBAJAM_LIVE_LASERS"), shadows = NbaEnv("NBAJAM_LIVE_SHADOWS");
    if (NbaEnvOn("NBAJAM_COURT_NO_CROWD")) fx.hide_crowd = true;
    if (NbaEnvOn("NBAJAM_COURT_STREET")) fx.street = true;
    // NBAJAM_COURT_NEON=1 (the neon court, grid on); NBAJAM_COURT_SKY=n; NBAJAM_GRID=height[,speed]
    if (NbaEnvOn("NBAJAM_COURT_NEON")) { fx.neon = true; fx.grid = true; }
    if (!NbaEnv("NBAJAM_COURT_SKY").empty()) fx.sky = std::atoi(NbaEnv("NBAJAM_COURT_SKY").c_str());
    if (const std::string g = NbaEnv("NBAJAM_GRID"); !g.empty()) {
      fx.grid = true;
      std::sscanf(g.c_str(), "%f,%f", &fx.grid_height, &fx.grid_speed);
    }
    if (!shadows.empty()) {
      const float t = float(std::atof(shadows.c_str()));
      fx.shadows = t > 0;
      if (t > 0) fx.shadow_strength = t;
    }
    float v[4] = {1, 1, 1, 1};
    if (!light.empty() && std::sscanf(light.c_str(), "%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3]) >= 3) {
      std::memcpy(fx.light, v, sizeof(fx.light));
      fx.rim = v[3];
    }
    if (!smoke.empty()) {
      const float t = float(std::atof(smoke.c_str()));
      fx.smoke = t > 0;
      if (t > 0) fx.smoke_thick = t;
    }
    if (!lasers.empty()) {
      const int n = std::atoi(lasers.c_str());
      fx.lasers = n > 0;
      if (n > 0) fx.laser_count = n;
    }
    // NBAJAM_LIVE_TRAILS=0 (none), d (dunks), j (any jump), a (moving fast)
    const std::string trails = NbaEnv("NBAJAM_LIVE_TRAILS");
    if (!trails.empty()) {
      fx.trails = trails[0] != '0';
      fx.trail_when = trails[0] == 'j' ? 1 : trails[0] == 'a' ? 2 : 0;
    }
    if (NbaEnv("NBAJAM_LIVE_FIRE") == "0") fx.fire_look = false;
    // NBAJAM_LIVE_PARTICLES=0 (none), r (confetti falling all the time)
    const std::string particles = NbaEnv("NBAJAM_LIVE_PARTICLES");
    if (particles == "0") fx.particles = false;
    if (particles == "r") fx.confetti = 2;
    NbaLiveRenderSetFx(fx);
    return true;
  }();
  (void)env;
  std::lock_guard<std::mutex> g(g_fx_lock);
  return g_fx;
}
static std::atomic<bool> g_hide_crowd{false};
bool NbaLiveHideCrowd() {
  (void)NbaLiveRenderFx();   // (the test variables, once)
  return g_hide_crowd.load(std::memory_order_relaxed);
}
static std::atomic<bool> g_neon{false};
bool NbaCourtOwnFloor() { return g_own_floor || g_neon.load(std::memory_order_relaxed); }
bool NbaLiveStreetCourt() {
  (void)NbaLiveRenderFx();
  return g_street.load(std::memory_order_relaxed) || g_neon.load(std::memory_order_relaxed);
}
bool NbaLiveNeonCourt() {
  (void)NbaLiveRenderFx();
  return g_neon.load(std::memory_order_relaxed);
}
int NbaLiveSkyOf(const NbaLiveFx& fx) { return fx.sky > 0 ? fx.sky : fx.neon ? 2 : 1; }
void NbaLiveRenderSetFx(const NbaLiveFx& in) {
  NbaLiveFx fx = in;
  for (int k = 0; k < 3; ++k) {
    fx.light[k] = std::clamp(fx.light[k], 0.0f, 1.0f);
    fx.smoke_colour[k] = std::clamp(fx.smoke_colour[k], 0.0f, 1.0f);
    fx.laser_colour[k] = std::clamp(fx.laser_colour[k], 0.0f, 1.0f);
  }
  fx.rim = std::clamp(fx.rim, 0.0f, 8.0f);
  fx.skin = std::clamp(fx.skin, 0.0f, 2.0f);
  fx.shine = std::clamp(fx.shine, 0.0f, 3.0f);
  fx.detail = std::clamp(fx.detail, 0.0f, 3.0f);
  fx.char_size = std::clamp(fx.char_size, 0.6f, 2.0f);
  fx.arena = std::clamp(fx.arena, 0.0f, 2.0f);
  g_char_size = fx.char_size;
  fx.smoke_thick = std::clamp(fx.smoke_thick, 0.1f, 10.0f);
  fx.smoke_height = std::clamp(fx.smoke_height, 1.0f, 40.0f);
  fx.smoke_amount = std::clamp(fx.smoke_amount, 10, kMaxPuffs);
  fx.smoke_size = std::clamp(fx.smoke_size, 0.25f, 4.0f);
  fx.smoke_speed = std::clamp(fx.smoke_speed, 0.0f, 10.0f);
  fx.laser_count = std::clamp(fx.laser_count, 1, 24);
  fx.laser_width = std::clamp(fx.laser_width, 0.05f, 3.0f);
  fx.laser_bright = std::clamp(fx.laser_bright, 0.0f, 4.0f);
  fx.laser_speed = std::clamp(fx.laser_speed, 0.0f, 10.0f);
  g_hide_crowd.store(fx.hide_crowd, std::memory_order_relaxed);
  if (fx.neon) fx.street = false;   // one court of ours
  fx.sky = std::clamp(fx.sky, 0, 5);
  fx.grid_height = std::clamp(fx.grid_height, -30.0f, 30.0f);
  fx.grid_spacing = std::clamp(fx.grid_spacing, 2.0f, 30.0f);
  fx.grid_bright = std::clamp(fx.grid_bright, 0.0f, 4.0f);
  for (float* o : {&fx.smoke_opacity, &fx.laser_opacity, &fx.particle_opacity, &fx.trail_opacity, &fx.grid_opacity,
                   &fx.neon_line_opacity})
    *o = std::clamp(*o, 0.0f, 1.0f);
  fx.grid_speed = std::clamp(fx.grid_speed, 0.0f, 80.0f);
  for (float& c : fx.grid_colour) c = std::clamp(c, 0.0f, 1.0f);
  for (float& c : fx.neon_line_colour) c = std::clamp(c, 0.0f, 1.0f);
  {   // a new sky: the atlas again (its pictures are made then)
    std::lock_guard<std::mutex> g(g_fx_lock);
    if (NbaLiveSkyOf(fx) != NbaLiveSkyOf(g_fx)) g_atlas_dirty = true;
  }
  g_street.store(fx.street, std::memory_order_relaxed);
  g_neon.store(fx.neon, std::memory_order_relaxed);
  fx.shadow_lights = std::clamp(fx.shadow_lights, 1, 4);
  fx.shadow_strength = std::clamp(fx.shadow_strength, 0.0f, 0.95f);
  fx.shadow_height = std::clamp(fx.shadow_height, 15.0f, 150.0f);
  fx.shadow_spread = std::clamp(fx.shadow_spread, 0.0f, 3.0f);
  fx.trail_when = std::clamp(fx.trail_when, 0, 2);
  fx.trail_count = std::clamp(fx.trail_count, 1, 8);
  fx.trail_gap = std::clamp(fx.trail_gap, 1, 3);
  fx.trail_strength = std::clamp(fx.trail_strength, 0.0f, 3.0f);
  for (float& c : fx.trail_colour) c = std::clamp(c, 0.0f, 1.0f);
  fx.particle_amount = std::clamp(fx.particle_amount, 0.0f, 3.0f);
  fx.confetti = std::clamp(fx.confetti, 0, 2);
  std::lock_guard<std::mutex> g(g_fx_lock);
  g_fx = fx;
}
void NbaLiveRenderLight(float rgb[3], float* rim) {
  const NbaLiveFx fx = NbaLiveRenderFx();
  std::memcpy(rgb, fx.light, sizeof(fx.light));
  *rim = fx.rim;
}

void NbaLiveRenderSettings(bool save) {
  {   // the characters chosen: live_render.character.<player> (".*": everyone) = name
    const std::string pre = "live_render.character.";
    if (save) {
      NbaSettingsErase(pre);
      std::lock_guard<std::mutex> g(g_choice_lock);
      for (auto [who, name] : g_choice) NbaSettingS(true, pre + who, name);
    } else {
      std::map<std::string, std::string> got;
      for (const auto& [k, v] : NbaSettingsSnapshot())
        if (k.rfind(pre, 0) == 0 && !v.empty()) got[k.substr(pre.size())] = v;
      std::lock_guard<std::mutex> g(g_choice_lock);
      if (got != g_choice) {
        g_choice = std::move(got);
        g_atlas_dirty = true;
      }
    }
  }
  {   // on / off, and in place of the game's players (the panel's two ticks; the demo sets them)
    bool on = g_on, hide = g_hide_game;
    NbaSettingB(save, "live_render.on", on);
    NbaSettingB(save, "live_render.hide_game", hide);
    if (!save) {
      if (on != g_on) NbaLiveRenderSet(on);
      g_hide_game = hide;
    }
  }
  NbaLiveFx fx = NbaLiveRenderFx();
  auto rgb = [&](const std::string& key, float* c) {
    NbaSettingF(save, key + "_r", c[0]);
    NbaSettingF(save, key + "_g", c[1]);
    NbaSettingF(save, key + "_b", c[2]);
  };
  rgb("live_render.light", fx.light);
  NbaSettingF(save, "live_render.rim", fx.rim);
  NbaSettingB(save, "live_render.material", fx.material);
  NbaSettingF(save, "live_render.material_skin", fx.skin);
  NbaSettingF(save, "live_render.material_shine", fx.shine);
  NbaSettingF(save, "live_render.material_detail", fx.detail);
  NbaSettingF(save, "live_render.character_size", fx.char_size);
  NbaSettingF(save, "live_render.arena_light", fx.arena);
  NbaSettingB(save, "live_render.smoke", fx.smoke);
  NbaSettingF(save, "live_render.smoke_thickness", fx.smoke_thick);
  NbaSettingF(save, "live_render.smoke_height", fx.smoke_height);
  NbaSettingI(save, "live_render.smoke_amount", fx.smoke_amount);
  NbaSettingF(save, "live_render.smoke_size", fx.smoke_size);
  NbaSettingF(save, "live_render.smoke_speed", fx.smoke_speed);
  rgb("live_render.smoke_colour", fx.smoke_colour);
  NbaSettingB(save, "live_render.lasers", fx.lasers);
  NbaSettingI(save, "live_render.laser_count", fx.laser_count);
  rgb("live_render.laser_colour", fx.laser_colour);
  NbaSettingB(save, "live_render.laser_rainbow", fx.laser_rainbow);
  NbaSettingF(save, "live_render.laser_width", fx.laser_width);
  NbaSettingF(save, "live_render.laser_brightness", fx.laser_bright);
  NbaSettingF(save, "live_render.laser_speed", fx.laser_speed);
  NbaSettingB(save, "court.hide_crowd", fx.hide_crowd);
  NbaSettingB(save, "court.street", fx.street);
  NbaSettingB(save, "court.neon", fx.neon);
  NbaSettingB(save, "court.neon_lines", fx.neon_lines);
  rgb("court.neon_line_colour", fx.neon_line_colour);
  NbaSettingI(save, "court.sky", fx.sky);
  NbaSettingB(save, "grid.on", fx.grid);
  NbaSettingF(save, "grid.height", fx.grid_height);
  NbaSettingF(save, "grid.spacing", fx.grid_spacing);
  rgb("grid.colour", fx.grid_colour);
  NbaSettingF(save, "grid.brightness", fx.grid_bright);
  NbaSettingF(save, "grid.opacity", fx.grid_opacity);
  NbaSettingF(save, "live_render.smoke_opacity", fx.smoke_opacity);
  NbaSettingF(save, "live_render.laser_opacity", fx.laser_opacity);
  NbaSettingF(save, "live_render.particle_opacity", fx.particle_opacity);
  NbaSettingF(save, "live_render.trail_opacity", fx.trail_opacity);
  NbaSettingF(save, "court.neon_line_opacity", fx.neon_line_opacity);
  NbaSettingF(save, "grid.speed", fx.grid_speed);
  NbaSettingB(save, "live_render.shadows", fx.shadows);
  NbaSettingI(save, "live_render.shadow_lights", fx.shadow_lights);
  NbaSettingF(save, "live_render.shadow_strength", fx.shadow_strength);
  NbaSettingF(save, "live_render.shadow_light_height", fx.shadow_height);
  NbaSettingF(save, "live_render.shadow_spread", fx.shadow_spread);
  NbaSettingB(save, "live_render.trails", fx.trails);
  NbaSettingI(save, "live_render.trail_when", fx.trail_when);
  NbaSettingI(save, "live_render.trail_count", fx.trail_count);
  NbaSettingI(save, "live_render.trail_gap", fx.trail_gap);
  NbaSettingF(save, "live_render.trail_strength", fx.trail_strength);
  rgb("live_render.trail_colour", fx.trail_colour);
  NbaSettingB(save, "live_render.fire_look", fx.fire_look);
  NbaSettingB(save, "live_render.particles", fx.particles);
  NbaSettingF(save, "live_render.particle_amount", fx.particle_amount);
  NbaSettingI(save, "live_render.confetti", fx.confetti);
  NbaSettingB(save, "live_render.dust", fx.dust);
  if (!save) NbaLiveRenderSetFx(fx);
}

// 0..1 shown as a percentage
static bool OpacitySlider(const char* label, float* v) {
  float pct = *v * 100.0f;
  if (!ImGui::SliderFloat(label, &pct, 0.0f, 100.0f, "%.0f%%")) return false;
  *v = pct / 100.0f;
  return true;
}

// The ARENA page (src/live_tweaks.cpp): the new player look on or off, then the court, sky,
// grid, light and shadows.
void NbaLiveRenderArenaUi() {
  bool live = NbaLiveRenderOn();
  if (ImGui::Checkbox("New player look (experimental)", &live)) NbaLiveRenderSet(live);
  ImGui::TextDisabled("Redraws the players, with real light and the show.");
  if (!live) {
    ImGui::TextDisabled("Turn it on for courts, skies, the grid and lighting.");
    return;
  }
  bool hide = NbaLiveRenderHidesGame();
  if (ImGui::Checkbox("Hide the game's own players", &hide)) NbaLiveRenderHideGame(hide);
  NbaLiveRenderArenaPanel();
}

// The PLAYER page's characters: one for everyone, or one per player on court
static void CharacterCombo(const char* label, const std::string& who, bool everyone) {
  std::string now;
  {
    std::lock_guard<std::mutex> g(g_choice_lock);
    auto it = g_choice.find(who);
    if (it != g_choice.end()) now = it->second;
  }
  const char* none = everyone ? "The game's players" : "As everyone";
  if (!ImGui::BeginCombo(label, now.empty() ? none : now.c_str())) return;
  std::string pick = now;
  bool chose = false;
  if (ImGui::Selectable(none, now.empty())) { pick.clear(); chose = true; }
  for (const Character& c : g_characters)
    if (ImGui::Selectable(c.name.c_str(), now == c.name)) { pick = c.name; chose = true; }
  if (!everyone && ImGui::Selectable("The game's own player", now == "-")) { pick = "-"; chose = true; }
  ImGui::EndCombo();
  if (!chose || pick == now) return;
  std::lock_guard<std::mutex> g(g_choice_lock);
  if (pick.empty()) g_choice.erase(who);
  else g_choice[who] = pick;
  g_atlas_dirty = true;
}

void NbaLiveRenderCharacterUi() {
  if (!NbaLiveRenderOn()) {
    ImGui::TextDisabled("Need the new player look (ARENA page).");
    return;
  }
  if (!g_loaded) {
    ImGui::TextDisabled("Ready once a match starts.");
    return;
  }
  if (g_characters.empty()) {
    ImGui::TextDisabled("None yet. In the editor: Animations > Bring in a model,");
    ImGui::TextDisabled("then Send to the game.");
    return;
  }
  CharacterCombo("Everyone##character", "*", true);
  for (const Dressed& d : g_dressed)
    if (d.skeleton && !d.who.empty()) CharacterCombo((d.who + "##character").c_str(), d.who, false);
  ImGui::TextDisabled("With every player a character, the photo heads go.");
  NbaLiveFx fx = NbaLiveRenderFx();
  bool set = ImGui::SliderFloat("Size", &fx.char_size, 0.6f, 2.0f, "%.2fx");
  ImGui::SameLine();
  if (ImGui::SmallButton("Normal##charsize")) { fx.char_size = 1; set = true; }
  set |= ImGui::Checkbox("Realistic shading", &fx.material);
  if (fx.material) {
    set |= ImGui::SliderFloat("Light through skin", &fx.skin, 0.0f, 2.0f, "%.2f");
    set |= ImGui::SliderFloat("Shine", &fx.shine, 0.0f, 3.0f, "%.2f");
    set |= ImGui::SliderFloat("Surface detail", &fx.detail, 0.0f, 3.0f, "%.2f");
    set |= ImGui::SliderFloat("Arena lights", &fx.arena, 0.0f, 2.0f, "%.2f");
  }
  ImGui::TextDisabled("Detail and shine come from the model's own maps.");
  if (set) NbaLiveRenderSetFx(fx);
}

// The EFFECTS page's show: afterimages, the burning look, particles, smoke, lasers.
void NbaLiveRenderShowUi() {
  if (!NbaLiveRenderOn()) {
    ImGui::TextDisabled("Need the new player look (ARENA page).");
    return;
  }
  NbaLiveRenderShowPanel();
}

void NbaLiveRenderArenaPanel() {
  NbaLiveFx fx = NbaLiveRenderFx();
  bool set = false;
  const ImGuiColorEditFlags kColour = ImGuiColorEditFlags_NoInputs;
  ImGui::SeparatorText("COURT");
  set |= ImGui::Checkbox("No crowd (empty arena)", &fx.hide_crowd);
  {
    int court = fx.neon ? 2 : fx.street ? 1 : 0;
    const int was = court;
    ImGui::TextUnformatted("Court");
    ImGui::SameLine();
    ImGui::RadioButton("Arena", &court, 0);
    ImGui::SameLine();
    ImGui::RadioButton("Street", &court, 1);
    ImGui::SameLine();
    ImGui::RadioButton("Neon grid", &court, 2);
    if (court != was) {
      fx.street = court == 1;
      fx.neon = court == 2;
      if (court == 2) fx.grid = true;   // the neon court's floor is the grid
      set = true;
    }
    if (court != 0) {
      ImGui::Indent();
      set |= ImGui::Combo("Sky", &fx.sky, "The court's own\0Rooftop (photo)\0Synthwave sunset\0Night city\0Starfield\0Plain dark\0");
      if (court == 2) {
        set |= ImGui::Checkbox("Court lines", &fx.neon_lines);
        ImGui::SameLine();
        set |= ImGui::ColorEdit3("##neonlines", fx.neon_line_colour, kColour);
        if (fx.neon_lines) set |= OpacitySlider("Lines' opacity", &fx.neon_line_opacity);
      }
      ImGui::Unindent();
    }
  }
  set |= ImGui::Checkbox("Grid", &fx.grid);
  if (fx.grid && ImGui::TreeNode("Grid##grid")) {
    set |= ImGui::SliderFloat("Height", &fx.grid_height, -30.0f, 30.0f, "%.1f ft");
    ImGui::SameLine();
    if (ImGui::SmallButton("Floor")) { fx.grid_height = 0; set = true; }
    set |= ImGui::SliderFloat("Spacing", &fx.grid_spacing, 2.0f, 30.0f, "%.1f ft");
    set |= ImGui::ColorEdit3("Colour##grid", fx.grid_colour, kColour);
    ImGui::SameLine();
    if (ImGui::SmallButton("Pink")) { fx.grid_colour[0] = 1; fx.grid_colour[1] = 0.2f; fx.grid_colour[2] = 0.8f; set = true; }
    ImGui::SameLine();
    if (ImGui::SmallButton("Cyan")) { fx.grid_colour[0] = 0.15f; fx.grid_colour[1] = 0.9f; fx.grid_colour[2] = 1; set = true; }
    ImGui::SameLine();
    if (ImGui::SmallButton("Purple")) { fx.grid_colour[0] = 0.6f; fx.grid_colour[1] = 0.25f; fx.grid_colour[2] = 1; set = true; }
    set |= ImGui::SliderFloat("Brightness##grid", &fx.grid_bright, 0.0f, 3.0f, "%.2f");
    set |= OpacitySlider("Opacity##grid", &fx.grid_opacity);
    set |= ImGui::SliderFloat("Scroll speed", &fx.grid_speed, 0.0f, 60.0f, "%.0f ft/s");
    ImGui::TreePop();
  }
  ImGui::SeparatorText("LIGHT");
  if (ImGui::TreeNode("Colour and rim lights")) {
    set |= ImGui::ColorEdit3("Colour##light", fx.light, kColour);
    ImGui::SameLine();
    if (ImGui::SmallButton("Red")) { fx.light[0] = 1; fx.light[1] = 0.25f; fx.light[2] = 0.15f; fx.rim = 1.6f; set = true; }
    ImGui::SameLine();
    if (ImGui::SmallButton("Game's")) { fx.light[0] = fx.light[1] = fx.light[2] = 1; fx.rim = 1; set = true; }
    set |= ImGui::SliderFloat("Rim lights", &fx.rim, 0.0f, 4.0f, "%.2f");
    ImGui::TreePop();
  }
  set |= ImGui::Checkbox("Shadows", &fx.shadows);
  if (fx.shadows && ImGui::TreeNode("Player shadows")) {
    set |= ImGui::SliderInt("Lights", &fx.shadow_lights, 1, 4);
    set |= ImGui::SliderFloat("Darkness", &fx.shadow_strength, 0.0f, 0.95f, "%.2f");
    set |= ImGui::SliderFloat("Light height", &fx.shadow_height, 15.0f, 150.0f, "%.0f");
    set |= ImGui::SliderFloat("Lights apart", &fx.shadow_spread, 0.0f, 3.0f, "%.2f");
    ImGui::TreePop();
  }
  if (set) NbaLiveRenderSetFx(fx);
}

void NbaLiveRenderShowPanel() {
  NbaLiveFx fx = NbaLiveRenderFx();
  bool set = false;
  const ImGuiColorEditFlags kColour = ImGuiColorEditFlags_NoInputs;
  set |= ImGui::Checkbox("Afterimages", &fx.trails);
  if (fx.trails && ImGui::TreeNode("Afterimages##trails")) {
    set |= ImGui::Combo("When", &fx.trail_when, "Dunks\0Any jump\0Moving fast\0");
    set |= ImGui::SliderInt("Ghosts", &fx.trail_count, 1, 8);
    set |= ImGui::SliderInt("Spacing", &fx.trail_gap, 1, 3);
    set |= ImGui::SliderFloat("Brightness", &fx.trail_strength, 0.0f, 3.0f, "%.2f");
    set |= OpacitySlider("Opacity##trails", &fx.trail_opacity);
    set |= ImGui::ColorEdit3("Colour##trails", fx.trail_colour, kColour);
    ImGui::SameLine();
    if (ImGui::SmallButton("Fire")) { fx.trail_colour[0] = 1; fx.trail_colour[1] = 0.45f; fx.trail_colour[2] = 0.1f; set = true; }
    ImGui::SameLine();
    if (ImGui::SmallButton("Ice")) { fx.trail_colour[0] = 0.3f; fx.trail_colour[1] = 0.7f; fx.trail_colour[2] = 1; set = true; }
    ImGui::TreePop();
  }
  set |= ImGui::Checkbox("On fire: burning look", &fx.fire_look);
  if (ImGui::IsItemHovered())
    ImGui::SetTooltip("A player on fire (the game's, or EFFECTS' shoe fire / fire trails) glows at his\n"
                      "edges and trails afterimages: orange, blue for team fire");
  set |= ImGui::Checkbox("Particles", &fx.particles);
  if (ImGui::IsItemHovered())
    ImGui::SetTooltip("Embers and sparks off a player on fire, sparks and confetti at a dunk,\n"
                      "dust where the dunker lands");
  if (fx.particles && ImGui::TreeNode("Particles##particles")) {
    set |= ImGui::SliderFloat("Amount##particles", &fx.particle_amount, 0.0f, 3.0f, "%.2f");
    set |= OpacitySlider("Opacity##particles", &fx.particle_opacity);
    set |= ImGui::Combo("Confetti", &fx.confetti, "Off\0At dunks\0Falling all the time\0");
    set |= ImGui::Checkbox("Dust at landings", &fx.dust);
    ImGui::TreePop();
  }
  set |= ImGui::Checkbox("Smoke on the court", &fx.smoke);
  if (fx.smoke && ImGui::TreeNode("Smoke")) {
    set |= ImGui::SliderFloat("Thickness", &fx.smoke_thick, 0.5f, 10.0f, "%.1f");
    set |= OpacitySlider("Opacity##smoke", &fx.smoke_opacity);
    set |= ImGui::SliderFloat("Height", &fx.smoke_height, 2.0f, 30.0f, "%.1f");
    ImGui::SameLine();
    ImGui::TextDisabled("(rims 13.4)");
    set |= ImGui::SliderInt("Puffs", &fx.smoke_amount, 20, kMaxPuffs);
    set |= ImGui::SliderFloat("Puff size", &fx.smoke_size, 0.25f, 3.0f, "%.2f");
    set |= ImGui::SliderFloat("Drift speed", &fx.smoke_speed, 0.0f, 5.0f, "%.2f");
    set |= ImGui::ColorEdit3("Colour##smoke", fx.smoke_colour, kColour);
    ImGui::TreePop();
  }
  set |= ImGui::Checkbox("Lasers", &fx.lasers);
  if (fx.lasers && ImGui::TreeNode("Laser show")) {
    set |= ImGui::SliderInt("Beams", &fx.laser_count, 1, 24);
    set |= ImGui::Checkbox("Rainbow", &fx.laser_rainbow);
    if (!fx.laser_rainbow) {
      ImGui::SameLine();
      set |= ImGui::ColorEdit3("Colour##laser", fx.laser_colour, kColour);
    }
    set |= ImGui::SliderFloat("Width", &fx.laser_width, 0.05f, 2.0f, "%.2f");
    set |= ImGui::SliderFloat("Brightness", &fx.laser_bright, 0.0f, 3.0f, "%.2f");
    set |= OpacitySlider("Opacity##lasers", &fx.laser_opacity);
    set |= ImGui::SliderFloat("Sweep speed", &fx.laser_speed, 0.0f, 5.0f, "%.2f");
    ImGui::TreePop();
  }
  if (set) NbaLiveRenderSetFx(fx);
}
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
  {   // the game's frames, whole (live_pose.cpp): a new entry for each, so "back" counts frames.
      // NBAJAM_LIVE_FRAMES=0 (tests): the old way - whatever is there when we draw, a new entry
      // whenever any of it has changed (players caught mid-frame, the camera from either side)
    static const bool frames = NbaEnv("NBAJAM_LIVE_FRAMES") != "0";
    static NbaLiveFrame frame;
    static uint64_t frame_id = 0;
    static Seen now;
    bool moved = false;
    if (frames && NbaLiveLatestFrame(&frame)) {
      if (frame.id != frame_id) {
        frame_id = frame.id;
        now.ok = frame.cam_ok;
        std::memcpy(now.V, frame.V, sizeof(now.V));
        std::memcpy(now.P, frame.P, sizeof(now.P));
        now.n = now.ok ? frame.n : 0;
        for (int k = 0; k < now.n; ++k) now.skels[k] = frame.skels[k];
        moved = true;
      }
    } else {
      now.ok = NbaLiveCamera(now.V, now.P);
      now.n = now.ok ? NbaLiveSkeletons(now.skels, 8) : 0;
      const Seen& last = g_seen[g_seen_at];
      moved = now.ok != last.ok || now.n != last.n || std::memcmp(now.V, last.V, sizeof(now.V)) != 0;
      for (int k = 0; k < now.n && !moved; ++k)
        moved = now.skels[k].skeleton != last.skels[k].skeleton ||
                std::memcmp(now.skels[k].p, last.skels[k].p, sizeof(float) * 3 * size_t(now.skels[k].joints)) != 0 ||
                std::memcmp(now.skels[k].q, last.skels[k].q, sizeof(float) * 4 * size_t(now.skels[k].joints)) != 0;
    }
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
      {
        std::lock_guard<std::mutex> g(g_repose_lock);
        g_repose_base.reset();
      }
      rex::graphics::SetExternalScene(std::make_shared<rex::graphics::ExternalScene>());
      g_mesh_live = true;
    }
    return;
  }
  static const std::string delay = NbaEnv("NBAJAM_LIVE_RENDER_DELAY");
  DrawPoses(Back(delay.empty() ? kDelay : std::atoi(delay.c_str())), 0);
}

// ---- in the game's pass: posed and lit on the GPU (rex/graphics/draw_observer.h)

struct ModelPart {
  uint32_t first_index = 0, index_count = 0;
};
std::vector<ModelPart> g_model_parts;   // as g_parts
uint32_t g_quad_first = 0;              // a unit quad in the floor's plane, after them (smoke)
constexpr size_t kBatch = 256;          // quads to a batch (bone indices are bytes)
uint32_t g_batch_first = 0;             // kBatch unit quads, quad i on bone i (particles)

// The rest-pose model, every part of every build, to the backend once
static void SendModel() {
  auto model = std::make_shared<rex::graphics::ExternalModel>();
  g_model_parts.clear();
  for (const Part& part : g_parts) {
    const uint32_t base = uint32_t(model->vertices.size());
    ModelPart mp;
    mp.first_index = uint32_t(model->indices.size());
    mp.index_count = uint32_t(part.tris.size());
    for (const Vertex& v : part.verts) {
      rex::graphics::ExternalSkinVertex o;
      std::memcpy(o.position, v.pos, sizeof(o.position));
      std::memcpy(o.normal, v.nrm, sizeof(o.normal));
      std::memcpy(o.uv, v.uv, sizeof(o.uv));
      std::memcpy(o.bone, v.bone, sizeof(o.bone));
      std::memcpy(o.weight, v.w, sizeof(o.weight));
      model->vertices.push_back(o);
    }
    for (uint16_t t : part.tris) model->indices.push_back(base + t);
    g_model_parts.push_back(mp);
  }
  {   // the quad: x, z in -1..1, facing up, on bone 0
    const uint32_t base = uint32_t(model->vertices.size());
    static const float kCorner[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
    for (const auto& c : kCorner) {
      rex::graphics::ExternalSkinVertex o{};
      o.position[0] = c[0];
      o.position[2] = c[1];
      o.normal[1] = 1;
      o.uv[0] = (c[0] + 1) / 2;
      o.uv[1] = (c[1] + 1) / 2;
      o.weight[0] = 1;
      model->vertices.push_back(o);
    }
    g_quad_first = uint32_t(model->indices.size());
    for (uint32_t t : {0u, 1u, 2u, 0u, 2u, 3u}) model->indices.push_back(base + t);
  }
  {   // the batch: the same quad kBatch times, each on its own bone - an item draws that many
    // particles, each placed by its own matrix
    g_batch_first = uint32_t(model->indices.size());
    static const float kCorner[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
    for (size_t q = 0; q < kBatch; ++q) {
      const uint32_t base = uint32_t(model->vertices.size());
      for (const auto& c : kCorner) {
        rex::graphics::ExternalSkinVertex o{};
        o.position[0] = c[0];
        o.position[2] = c[1];
        o.normal[1] = 1;
        o.uv[0] = (c[0] + 1) / 2;
        o.uv[1] = (c[1] + 1) / 2;
        o.bone[0] = uint8_t(q);
        o.weight[0] = 1;
        model->vertices.push_back(o);
      }
      for (uint32_t t : {0u, 1u, 2u, 0u, 2u, 3u}) model->indices.push_back(base + t);
    }
  }
  REXLOG_INFO("live render: model of {} vertices to the backend", model->vertices.size());
  rex::graphics::SetExternalModel(std::move(model));
}

// A part's look: the game's lighting for that part (its draw's constants - his own, else any
// player's), his picture in the atlas, else a flat colour
static void FillLook(rex::graphics::ExternalLook& look, const float VP[16], const float V[16], int role, int dressed,
                     const NbaPlayerDraws* own, const NbaPlayerDraws* any, const float flat[3]) {
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c) look.view_proj[r][c] = VP[r * 4 + c];
  const int which = role == 1 ? 0 : role == 0 || role == 4 ? 1 : 2;   // jersey, body, shoes draws
  const NbaPlayerPartDraw* pd = own && own->part[which].seen ? &own->part[which]
                                : any && any->part[which].seen ? &any->part[which] : nullptr;
  // The game's bone matrices are in view space (its c200..c202 are the identity, its matcaps a
  // view-space lit sphere with a rim mask in the alpha): ours are in world space, so the normal is
  // turned by the view first (row-vector: n_view = n * V), then by c200..c202
  for (int i = 0; i < 3; ++i)
    for (int k = 0; k < 3; ++k) {
      float sum = 0;
      for (int j = 0; j < 3; ++j) sum += V[i * 4 + j] * (pd ? pd->Vs(200 + j)[k] : (j == k ? 1.0f : 0.0f));
      look.normal_to_light[i][k] = sum;
    }
  // the picture
  bool pictured = false;
  if (role == 4) {   // a character's own picture, in his place's slot
    pictured = dressed >= 0;
    if (pictured) {
      const int* slot = kCharSlot[dressed];
      look.albedo_rect[0] = (slot[0] + 0.5f) / kAtlasW;
      look.albedo_rect[1] = (slot[1] + 0.5f) / kAtlasH;
      look.albedo_rect[2] = (slot[2] - 1.0f) / kAtlasW;
      look.albedo_rect[3] = (slot[2] - 1.0f) / kAtlasH;
      // as a material: his normal map (if his character has one), shine, skin
      const NbaLiveFx fx = NbaLiveRenderFx();
      if (fx.material) {
        const int c = CharacterOf(g_dressed[dressed].who);
        if (c >= 0 && !g_characters[c].bumps.empty()) {
          look.normal_rect[0] = look.albedo_rect[0];
          look.normal_rect[1] = (slot[1] + kCharNormalsY + 0.5f) / kAtlasH;
          look.normal_rect[2] = look.albedo_rect[2];
          look.normal_rect[3] = look.albedo_rect[3];
        }
        look.material[0] = 1;
        look.material[1] = fx.skin;
        look.material[2] = fx.shine;
        look.material[3] = fx.detail;
        // the arena's lights from above: the world's up (y) in the lights' space (row 1 of the turn)
        const float* u = look.normal_to_light[1];
        const float ul = std::sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
        if (ul > 1e-6f)
          for (int i = 0; i < 3; ++i) look.arena[i] = u[i] / ul;
        look.arena[3] = fx.arena;
      }
    }
  } else if (dressed >= 0) {
    const Dressed& d = g_dressed[dressed];
    const int y = role == 1 ? kJerseyY : role == 0 ? kBodyY : kShoesY, size = role == 2 ? 256 : 512;
    const std::string& name = role == 1 ? d.kit.jersey : role == 0 ? d.kit.body : d.kit.shoes;
    auto it = g_pics.find(name);
    pictured = it != g_pics.end() && !it->second.rgba.empty() && (role != 0 || d.tints);
    if (pictured) {
      look.albedo_rect[0] = (dressed * 512 + 0.5f) / kAtlasW;
      look.albedo_rect[1] = (y + 0.5f) / kAtlasH;
      look.albedo_rect[2] = (size - 1.0f) / kAtlasW;
      look.albedo_rect[3] = (size - 1.0f) / kAtlasH;
    }
  }
  if (!pictured) {
    look.albedo_rect[0] = kWhiteU;
    look.albedo_rect[1] = kWhiteV;
    for (int k = 0; k < 3; ++k) look.tint[k] = flat[k];
    look.tint[3] = 1;
  }
  // the matcap and lights (none known: the matcap is the white patch, no lights - flat)
  const int slot = pd ? MatcapSlot(*pd) : -1;
  if (slot >= 0) {
    look.matcap_rect[0] = (slot * kMatcapStep + 0.5f) / kAtlasW;
    look.matcap_rect[1] = (kMatcapRow + 0.5f) / kAtlasH;
    look.matcap_rect[2] = (kMatcapSize - 1.0f) / kAtlasW;
    look.matcap_rect[3] = (kMatcapSize - 1.0f) / kAtlasH;
  } else {
    look.matcap_rect[0] = kWhiteU;
    look.matcap_rect[1] = kWhiteV;
  }
  if (pd) {
    static const int kLights[3][2] = {{201, 202}, {197, 198}, {199, 200}};
    float light[3], rim;
    NbaLiveRenderLight(light, &rim);
    for (int l = 0; l < 2; ++l) {
      std::memcpy(look.light_dir[l], pd->Ps(kLights[which][l]), 16);
      for (int k = 0; k < 3; ++k) look.light_colour[l][k] = pd->Ps(193 + l)[k] * light[k] * rim;
    }
    // the flash: towards c200 by c199.x (jersey), c196 by c195.x (body, shoes); his own only
    if (pictured && own && own->part[which].seen) {
      const NbaPlayerPartDraw& o = own->part[which];
      const float* colour = o.Ps(which == 0 ? 200 : 196);
      for (int k = 0; k < 3; ++k) look.tint[k] = colour[k];
      look.tint[3] = std::clamp(o.Ps(which == 0 ? 199 : 195)[0], 0.0f, 1.0f);
    }
  }
  look.opacity[0] = 1;
}

// The smoke: blended after the players (they write depth, the puffs only test it), far to near
// A look for the show's pictures: unlit (the white patch's matcap), its picture's alpha
static rex::graphics::ExternalLook FxLook(const float VP[16], float x, float y, float size) {
  rex::graphics::ExternalLook look{};
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c) look.view_proj[r][c] = VP[r * 4 + c];
  for (int i = 0; i < 3; ++i) look.normal_to_light[i][i] = 1;
  look.albedo_rect[0] = (x + 0.5f) / kAtlasW;
  look.albedo_rect[1] = (y + 0.5f) / kAtlasH;
  look.albedo_rect[2] = (size - 1.0f) / kAtlasW;
  look.albedo_rect[3] = (size - 1.0f) / kAtlasH;
  look.matcap_rect[0] = kWhiteU;
  look.matcap_rect[1] = kWhiteV;
  look.opacity[1] = 1;
  return look;
}

// The unit quad placed: its x along a, its z along b, its middle at p
static void PutQuad(rex::graphics::ExternalScene& scene, uint32_t look, const float a[3], const float b[3], const float p[3]) {
  // the third column (the normal's) is a x b, unused by the unlit look but kept sane
  const float n[3] = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
  const float m[12] = {a[0], n[0], b[0], p[0], a[1], n[1], b[1], p[1], a[2], n[2], b[2], p[2]};
  const uint32_t first_matrix = uint32_t(scene.matrices.size() / 12);
  scene.matrices.insert(scene.matrices.end(), m, m + 12);
  scene.items.push_back({g_quad_first, 6, first_matrix, look});
}

static void SmokeScene(rex::graphics::ExternalScene& scene, const float VP[16], const float V[16], const NbaLiveFx& fx,
                       const float eye[3], float dt) {
  PuffsStep(dt, fx.smoke_speed);
  const float right[3] = {V[0], V[4], V[8]}, up[3] = {V[1], V[5], V[9]};   // the camera's, in the world
  static std::vector<std::pair<float, const Puff*>> order;
  order.clear();
  const int amount = std::min<int>(fx.smoke_amount, int(g_puffs.size()));
  auto height = [&](const Puff& p) { return 0.3f + p.h * (fx.smoke_height - 0.3f); };
  for (int i = 0; i < amount; ++i) {
    const Puff& p = g_puffs[i];
    const float dx = p.x - eye[0], dy = height(p) - eye[1], dz = p.z - eye[2];
    order.push_back({dx * dx + dy * dy + dz * dz, &p});
  }
  std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  float light[3], rim;
  NbaLiveRenderLight(light, &rim);
  const uint32_t look_base = uint32_t(scene.looks.size());
  for (int v = 0; v < 4; ++v) {   // one look per puff picture...
    rex::graphics::ExternalLook look =
        FxLook(VP, float(kSmokeX + (v & 1) * kSmokeSize), float(kSmokeY + (v >> 1) * kSmokeSize), float(kSmokeSize));
    for (int k = 0; k < 3; ++k) look.tint[k] = fx.smoke_colour[k] * (0.8f + 0.2f * light[k]);   // a touch of the light
    look.tint[3] = 0.5f;
    scene.looks.push_back(look);
  }
  for (const auto& [dist, p] : order) {
    // ...and its opacity: how strong, a slow breathing, fading in and out at the ends of its drift
    const float ends = Clamp01((56 - std::abs(p->x)) / 10) * Clamp01((kPuffZ - std::abs(p->z)) / 5);
    const float alpha = std::min(0.95f, p->alpha * fx.smoke_thick * (0.75f + 0.25f * std::sin(p->phase)) * ends);
    if (alpha < 0.01f) continue;
    rex::graphics::ExternalLook look = scene.looks[look_base + p->variant];
    look.opacity[0] = alpha;
    scene.looks.push_back(look);
    const float size = p->size * fx.smoke_size, y = height(*p), c = std::cos(p->turn), s = std::sin(p->turn);
    const float at[3] = {p->x, y, p->z};
    if (y < size * 0.55f) {   // near the floor: lying on it
      const float a[3] = {c * size, 0, -s * size}, b[3] = {s * size, 0, c * size};
      PutQuad(scene, uint32_t(scene.looks.size() - 1), a, b, at);
    } else {                  // higher: facing the camera, turned in its plane
      float a[3], b[3];
      for (int k = 0; k < 3; ++k) {
        a[k] = (c * right[k] + s * up[k]) * size;
        b[k] = (-s * right[k] + c * up[k]) * size;
      }
      PutQuad(scene, uint32_t(scene.looks.size() - 1), a, b, at);
    }
  }
}

// The lasers: rigs in a ring high over the court, each beam's spot on the floor sweeping in its
// own slow figure; the beam and its spot, added to what's there
static void LaserScene(rex::graphics::ExternalScene& scene, const float VP[16], const NbaLiveFx& fx, const float eye[3],
                       float dt) {
  static float t = 0;
  t += dt * fx.laser_speed;
  const int n = fx.laser_count;
  for (int i = 0; i < n; ++i) {
    const float ring = 6.2832f * (i + 0.5f) / n;
    const float rig[3] = {54 * std::cos(ring), 46, 36 * std::sin(ring)};
    const float w1 = 0.35f + 0.5f * Hash2(i, 1, 7), w2 = 0.3f + 0.5f * Hash2(i, 2, 7);
    const float spot[3] = {40 * std::sin(t * w1 + 6.2832f * Hash2(i, 3, 7)), 0.06f,
                           22 * std::sin(t * w2 + 6.2832f * Hash2(i, 4, 7))};
    // its colour: its own hue going round, or the one colour
    float colour[3];
    if (fx.laser_rainbow) {
      const float h = std::fmod(float(i) / n + t * 0.03f, 1.0f) * 6;
      for (int k = 0; k < 3; ++k) {
        const float d = std::fmod(h + (k == 0 ? 0 : k == 1 ? 4 : 2), 6.0f);   // r g b
        colour[k] = Clamp01(std::abs(d - 3) - 1);
      }
    } else {
      std::memcpy(colour, fx.laser_colour, sizeof(colour));
    }
    auto glow = [&](float x, float y, float size, float strength) {
      rex::graphics::ExternalLook look = FxLook(VP, x, y, size);
      for (int k = 0; k < 3; ++k) look.tint[k] = (0.15f + 0.85f * colour[k]) * fx.laser_bright * strength;
      look.tint[3] = 1;
      look.opacity[0] = 1;
      look.opacity[2] = 1;   // added
      scene.looks.push_back(look);
      return uint32_t(scene.looks.size() - 1);
    };
    // the beam: from the rig to the spot, turned about its length to face the camera
    float d[3], mid[3], to_eye[3];
    for (int k = 0; k < 3; ++k) {
      d[k] = spot[k] - rig[k];
      mid[k] = (spot[k] + rig[k]) / 2;
      to_eye[k] = eye[k] - mid[k];
    }
    float side[3] = {d[1] * to_eye[2] - d[2] * to_eye[1], d[2] * to_eye[0] - d[0] * to_eye[2], d[0] * to_eye[1] - d[1] * to_eye[0]};
    const float len = std::sqrt(side[0] * side[0] + side[1] * side[1] + side[2] * side[2]);
    if (len < 1e-4f) continue;
    float half[3];
    for (int k = 0; k < 3; ++k) {
      side[k] *= fx.laser_width * 2 / len;   // the picture's glow is wider than its core
      half[k] = d[k] / 2;
    }
    PutQuad(scene, glow(float(kBeamX), float(kBeamY), float(kGlowSize), 1.0f), side, half, mid);
    // the spot on the floor
    const float r = 1.6f + fx.laser_width * 4;
    const float fa[3] = {r, 0, 0}, fb[3] = {0, 0, r};
    PutQuad(scene, glow(float(kSpotX), float(kSpotY), float(kGlowSize), 1.2f), fa, fb, spot);
  }
}

// The players' shadows: each light over the court flattens every player onto the floor (a plane
// just above it - each light its own, a hair higher, so where two shadows overlap both darken),
// drawn black and blended, each pixel once (the backend's shadow mode). The lights' darkness is
// split so that under a player, where all their shadows meet, it is the strength asked for.
static void ShadowScene(rex::graphics::ExternalScene& scene, const float VP[16], const NbaLiveFx& fx,
                        size_t players_begin, size_t players_end) {
  const int n = fx.shadow_lights;
  const float alpha = 1 - std::pow(1 - fx.shadow_strength, 1.0f / n);
  for (int i = 0; i < n; ++i) {
    // the lights: one over centre court, or a ring round it (wider along the court)
    float L[4] = {0, fx.shadow_height, 0, 1};
    if (n > 1) {
      const float a = 6.2832f * i / n + (n == 4 ? 0.7854f : 0.0f);
      L[0] = 26 * fx.shadow_spread * std::cos(a);
      L[2] = 14 * fx.shadow_spread * std::sin(a);
    }
    // onto the plane y = h (row-vector: p' = p S): S = (P.L) I - P L^T, P = (0, 1, 0, -h)
    // (clear of the floor's depth: nearer, it fights it - a mottled shadow)
    const float h = 0.3f + 0.08f * i;
    const float P[4] = {0, 1, 0, -h};
    const float dot = P[0] * L[0] + P[1] * L[1] + P[2] * L[2] + P[3] * L[3];
    float S[16];
    for (int r = 0; r < 4; ++r)
      for (int c = 0; c < 4; ++c) S[r * 4 + c] = (r == c ? dot : 0.0f) - P[r] * L[c];
    rex::graphics::ExternalLook look{};
    for (int r = 0; r < 4; ++r)
      for (int c = 0; c < 4; ++c)
        look.view_proj[r][c] = S[r * 4] * VP[c] + S[r * 4 + 1] * VP[4 + c] + S[r * 4 + 2] * VP[8 + c] +
                               S[r * 4 + 3] * VP[12 + c];
    look.tint[3] = 1;          // black
    look.opacity[0] = alpha;
    look.opacity[3] = 1;       // a shadow
    scene.looks.push_back(look);
    const uint32_t li = uint32_t(scene.looks.size() - 1);
    for (size_t it = players_begin; it < players_end; ++it) {
      rex::graphics::ExternalItem item = scene.items[it];
      item.look = li;
      scene.items.push_back(item);
    }
  }
}

static void CourtFloorScene(rex::graphics::ExternalScene& scene, const float VP[16]);

// The street court's backdrop and fence (opaque backdrop and posts, blended wire), with the
// players: the game's arena is gone (draw_hook), so behind the court is ours.
static void SkyScene(rex::graphics::ExternalScene& scene, const float VP[16], const float V[16], const float P[16],
                     const float eye[3], int sky);
static void StreetLines(rex::graphics::ExternalScene& scene, const float VP[16]);
static void GridScene(rex::graphics::ExternalScene& scene, const float VP[16], const NbaLiveFx& fx, const float eye[3]);
static void NeonLinesScene(rex::graphics::ExternalScene& scene, const float VP[16], const NbaLiveFx& fx);
static void FadeLooks(rex::graphics::ExternalScene& scene, size_t from, float k);
static rex::graphics::ExternalLook GlowLook(const float VP[16], const float colour[3], float strength);
float g_horizon_r = 200;   // how far our floor runs from the eye (SkyScene; the grid goes as far)
float g_horizon_f[2] = {0, -1}, g_horizon_rt[2] = {1, 0};   // the camera's forward and right on the floor then
float g_grid_t = 0;   // the grid's clock, seconds (GridScene; the painted floor scrolls with it)
float g_horizon_y = 0.35f, g_join_u = 100;   // our horizon on the screen; the floor ahead at the floors' join row (SkyScene)
bool g_wide_lens = false;   // the camera's lens is wide (ours: dunk cam, behind, first person): real perspective
constexpr float kJoinUnder = 0.35f;   // the join row, this far under the horizon

static void CourtScene(rex::graphics::ExternalScene& scene, const float VP[16], const float V[16], const float P[16],
                       const float eye[3]) {
  CourtLoad();
  const NbaLiveFx fx = NbaLiveRenderFx();
  const int sky = NbaLiveSkyOf(fx);
  if (sky != 1) SkyScene(scene, VP, V, P, eye, sky);
  if (fx.neon) {   // the neon court: the sky, the court's lines in neon - and the void
    if (fx.neon_lines) {
      const size_t from = scene.looks.size();
      NeonLinesScene(scene, VP, fx);
      FadeLooks(scene, from, fx.neon_line_opacity);
    }
    return;
  }
  // which side the camera watches from: the fence and the backdrop on the others
  const float side = eye[2] >= 0 ? 1.0f : -1.0f;
  const float up[3] = {0, 1, 0};
  auto look_at = [&](float x, float y, float w, float h) {   // a picture's rect, in atlas pixels
    rex::graphics::ExternalLook look = FxLook(VP, 0, 0, 1);
    look.albedo_rect[0] = x / kAtlasW;
    look.albedo_rect[1] = y / kAtlasH;
    look.albedo_rect[2] = w / kAtlasW;
    look.albedo_rect[3] = h / kAtlasH;
    return look;
  };
  // the backdrop: half a cylinder round the eye, facing the far side, its rows evenly in height
  // from 12 degrees below its horizon to 50 above (as the picture is made)
  if (!g_court.backdrop.rgba.empty() && sky == 1) {
    constexpr int kSegments = 48;
    static const float kR = [] {
      const std::string r = NbaEnv("NBAJAM_COURT_BACKDROP_R");
      return r.empty() ? 140.0f : float(std::atof(r.c_str()));
    }();
    constexpr float kPi = 3.14159265f;
    const float f[3] = {0, 0, -side}, r[3] = {side, 0, 0};   // forward, right (f x up)
    // the panorama's horizon not at the eye's height (the camera looks down on the court: it would
    // see only the panorama's ground, a wall of it) but a little below the fence's top
    static const float kHorizon = [] {
      const std::string h = NbaEnv("NBAJAM_COURT_HORIZON");
      return h.empty() ? 0.0f : float(std::atof(h.c_str()));
    }();
    const float y_top = kHorizon + kR * std::tan(50 * kPi / 180), y_bottom = kHorizon + kR * std::tan(-12 * kPi / 180);
    for (int i = 0; i < kSegments; ++i) {
      const float t0 = -kPi / 2 + kPi * i / kSegments, t1 = -kPi / 2 + kPi * (i + 1) / kSegments;
      float p0[3], p1[3];
      for (int k = 0; k < 3; ++k) {
        p0[k] = eye[k] + kR * (f[k] * std::cos(t0) + r[k] * std::sin(t0));
        p1[k] = eye[k] + kR * (f[k] * std::cos(t1) + r[k] * std::sin(t1));
      }
      const float a[3] = {(p1[0] - p0[0]) / 2, 0, (p1[2] - p0[2]) / 2};
      const float b[3] = {0, -(y_top - y_bottom) / 2, 0};   // v down the picture
      const float mid[3] = {(p0[0] + p1[0]) / 2, (y_top + y_bottom) / 2, (p0[2] + p1[2]) / 2};
      const float u0 = float(kBackdropW) * i / kSegments, u1 = float(kBackdropW) * (i + 1) / kSegments;
      rex::graphics::ExternalLook look = look_at(u0, kBackdropY + 0.5f, u1 - u0, kBackdropH - 1.0f);
      look.opacity[0] = 1;   // opaque
      look.opacity[1] = 0;
      scene.looks.push_back(look);
      PutQuad(scene, uint32_t(scene.looks.size() - 1), a, b, mid);
    }
  }
  // the fence: on the far side and the ends, 12 high, panels 8 wide in two rows of 6
  constexpr float kX = 56, kZ = 32, kPanel = 8, kRow = 6, kHigh = 12;
  struct Run { float x0, z0, x1, z1; };
  const Run runs[3] = {{-kX, -side * kZ, kX, -side * kZ}, {-kX, side * kZ, -kX, -side * kZ}, {kX, -side * kZ, kX, side * kZ}};
  rex::graphics::ExternalLook wire = look_at(kFenceX + 0.5f, kFenceY + 0.5f, kFenceSize - 1.0f, kFenceSize - 1.0f);
  wire.opacity[0] = 0.999f;   // blended, by the picture's alpha
  wire.opacity[1] = 1;
  scene.looks.push_back(wire);
  const uint32_t wire_look = uint32_t(scene.looks.size() - 1);
  rex::graphics::ExternalLook post = FxLook(VP, kAtlasW - 6.0f, kAtlasH - 6.0f, 4);   // the white patch
  post.opacity[0] = 1;   // opaque
  post.opacity[1] = 0;
  post.tint[0] = 0.32f;
  post.tint[1] = 0.33f;
  post.tint[2] = 0.35f;
  post.tint[3] = 1;
  scene.looks.push_back(post);
  const uint32_t post_look = uint32_t(scene.looks.size() - 1);
  for (const Run& run : runs) {
    const float dx = run.x1 - run.x0, dz = run.z1 - run.z0, len = std::sqrt(dx * dx + dz * dz);
    const int panels = std::max(1, int(std::lround(len / kPanel)));
    const float step[3] = {dx / panels, 0, dz / panels};
    for (int i = 0; i < panels; ++i) {
      for (int row = 0; row < 2; ++row) {
        const float a[3] = {step[0] / 2, 0, step[2] / 2}, b[3] = {0, -kRow / 2, 0};
        const float mid[3] = {run.x0 + step[0] * (i + 0.5f), kRow * (row + 0.5f), run.z0 + step[2] * (i + 0.5f)};
        PutQuad(scene, wire_look, a, b, mid);
      }
    }
    // the posts, at each panel's edge, and the top rail: facing the camera
    for (int i = 0; i <= panels; ++i) {
      const float at[3] = {run.x0 + step[0] * i, kHigh / 2, run.z0 + step[2] * i};
      const float to_eye[3] = {eye[0] - at[0], 0, eye[2] - at[2]};
      float across[3] = {up[1] * to_eye[2] - up[2] * to_eye[1], up[2] * to_eye[0] - up[0] * to_eye[2],
                         up[0] * to_eye[1] - up[1] * to_eye[0]};
      const float l = std::sqrt(across[0] * across[0] + across[2] * across[2]);
      if (l < 1e-4f) continue;
      for (float& c : across) c *= 0.18f / l;
      const float b[3] = {0, -(kHigh + 0.4f) / 2, 0};
      const float mid[3] = {at[0], (kHigh + 0.4f) / 2, at[2]};
      PutQuad(scene, post_look, across, b, mid);
    }
    const float rail_a[3] = {dx / 2, 0, dz / 2}, rail_b[3] = {0, -0.12f, 0};
    const float rail_mid[3] = {(run.x0 + run.x1) / 2, kHigh, (run.z0 + run.z1) / 2};
    PutQuad(scene, post_look, rail_a, rail_b, rail_mid);
  }
  CourtFloorScene(scene, VP);
}

// The street court's floor: asphalt tiles (12 feet, each turned or flipped by its place - the
// repeat less plain) out to the fence, and painted lines - the game's court (94 x 50, hoops 39.9
// from the middle) in worn white
static void CourtFloorScene(rex::graphics::ExternalScene& scene, const float VP[16]) {
  if (g_own_floor) {
    rex::graphics::ExternalLook look = FxLook(VP, float(kAsphaltX), float(kAsphaltY), float(kAsphaltSize));
    look.opacity[0] = 1;   // opaque
    look.opacity[1] = 0;
    scene.looks.push_back(look);
    const uint32_t asphalt = uint32_t(scene.looks.size() - 1);
    constexpr float kTile = 12, kX = 66, kZ = 42;
    for (int i = 0; float(i) * kTile < 2 * kX; ++i) {
      for (int j = 0; float(j) * kTile < 2 * kZ; ++j) {
        const uint32_t h = uint32_t(i * 73856093) ^ uint32_t(j * 19349663);
        const float sa = (h & 1) ? 1.0f : -1.0f, sb = (h & 2) ? 1.0f : -1.0f, half = kTile / 2;
        float a[3] = {sa * half, 0, 0}, b[3] = {0, 0, sb * half};
        if (h & 4) {   // turned a quarter
          std::swap(a[0], a[2]);
          std::swap(b[0], b[2]);
        }
        const float mid[3] = {-kX + (i + 0.5f) * kTile, 0, -kZ + (j + 0.5f) * kTile};
        PutQuad(scene, asphalt, a, b, mid);
      }
    }
  }
  // the lines (on the game's floor too with NBAJAM_COURT_KEEP_FLOOR, to line them up)
  StreetLines(scene, VP);
}

// The game's court's lines, as segments for `put` (x0, z0, x1, z1): its outline, the halfway
// line and circle, each end's key, free throw circle and three-point line
template <class Put>
static void CourtLines(Put&& line) {
  auto arc = [&](float cx, float cz, float r, float t0, float t1, int n) {   // angles from +x, toward +z
    for (int i = 0; i < n; ++i) {
      const float a0 = t0 + (t1 - t0) * i / n, a1 = t0 + (t1 - t0) * (i + 1) / n;
      // each piece a little long, the joints closed
      const float e = (a1 - a0) * 0.08f;
      line(cx + r * std::cos(a0 - e), cz + r * std::sin(a0 - e), cx + r * std::cos(a1 + e), cz + r * std::sin(a1 + e));
    }
  };
  // half length, half width, the three's centre x, its radius, corner z, key half width, free
  // throw x - the game's floor's (lengths: its TuneableCourtData; the three measured off its floor
  // picture: wider than the data's 23.75). NBAJAM_COURT_LINES=... the seven, for lining them up.
  static const std::array<float, 7> c = [] {
    std::array<float, 7> v = {41.55f, 25.82f, 38.7f, 27.4f, 21.5f, 9.5f, 22.55f};
    const std::string s = NbaEnv("NBAJAM_COURT_LINES");
    if (!s.empty())
      std::sscanf(s.c_str(), "%f,%f,%f,%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]);
    return v;
  }();
  const float L = c[0], W = c[1], hoop = c[2], three = c[3], corner = c[4], key = c[5], ft = c[6];
  constexpr float kPi = 3.14159265f;
  line(-L, -W, L, -W);
  line(-L, W, L, W);
  line(-L, -W, -L, W);
  line(L, -W, L, W);
  line(0, -W, 0, W);
  arc(0, 0, 6, 0, 2 * kPi, 40);
  for (int side = -1; side <= 1; side += 2) {
    const float s = float(side);
    line(s * L, -key, s * ft, -key);
    line(s * L, key, s * ft, key);
    line(s * ft, -key, s * ft, key);
    arc(s * ft, 0, 6, 0, 2 * kPi, 32);
    const float t = std::asin(std::min(1.0f, corner / three));   // where the arc meets the corners
    const float join = s * hoop - s * three * std::cos(t);
    line(s * L, -corner, join, -corner);
    line(s * L, corner, join, corner);
    if (side < 0) arc(-hoop, 0, three, -t, t, 36);
    else arc(hoop, 0, three, kPi - t, kPi + t, 36);
  }
}

static void StreetLines(rex::graphics::ExternalScene& scene, const float VP[16]) {
  rex::graphics::ExternalLook paint = FxLook(VP, kAtlasW - 6.0f, kAtlasH - 6.0f, 4);   // the white patch
  paint.opacity[0] = 1;
  paint.opacity[1] = 0;
  paint.tint[0] = 0.78f;
  paint.tint[1] = 0.78f;
  paint.tint[2] = 0.74f;
  paint.tint[3] = 1;
  scene.looks.push_back(paint);
  const uint32_t line_look = uint32_t(scene.looks.size() - 1);
  constexpr float kY = 0.05f, kW = 0.35f;   // a hair above the floor; the paint's width
  auto line = [&](float x0, float z0, float x1, float z1) {
    const float dx = x1 - x0, dz = z1 - z0, l = std::sqrt(dx * dx + dz * dz);
    if (l < 1e-4f) return;
    const float a[3] = {dx / 2, 0, dz / 2}, b[3] = {-dz / l * kW / 2, 0, dx / l * kW / 2};
    const float mid[3] = {(x0 + x1) / 2, kY, (z0 + z1) / 2};
    PutQuad(scene, line_look, a, b, mid);
  };
  CourtLines(line);
}

// Soft shadows under the players on our floor (the game's went with its floor): a blob round the
// middle of each one's joints, smaller and fainter the higher his feet are
static void BlobScene(rex::graphics::ExternalScene& scene, const float VP[16], const NbaLiveSkeleton* skels, int n) {
  if (g_court.blob.rgba.empty() || !g_own_floor) return;
  for (int s = 0; s < n; ++s) {
    const NbaLiveSkeleton& k = skels[s];
    if (k.joints <= 0) continue;
    float cx = 0, cz = 0, low = 1e9f;
    for (int j = 0; j < k.joints; ++j) {
      cx += k.p[j][0];
      cz += k.p[j][2];
      low = std::min(low, k.p[j][1]);
    }
    cx /= float(k.joints);
    cz /= float(k.joints);
    const float up = std::clamp(low / 9.0f, 0.0f, 1.0f);   // 0 on the floor .. 1 well up
    rex::graphics::ExternalLook look = FxLook(VP, float(kBlobX), float(kBlobY), float(kBlobSize));
    look.tint[3] = 1;   // black, by the picture's alpha
    look.opacity[0] = 0.5f * (1 - 0.75f * up);
    look.opacity[1] = 1;
    scene.looks.push_back(look);
    const float r = 2.4f * (1 - 0.35f * up);
    const float a[3] = {r, 0, 0}, b[3] = {0, 0, r}, mid[3] = {cx, 0.07f, cz};
    PutQuad(scene, uint32_t(scene.looks.size() - 1), a, b, mid);
  }
}

// The chain nets, in place of the game's: from twelve hooks round each rim, chains in diamonds
// down to a narrower ring - each a strip of the chain picture turned to the eye. Late (drawn over
// the game's world, tested against it, not written: the ball shows through between the links).
static void NetScene(rex::graphics::ExternalScene& scene, const float VP[16], const float eye[3]) {
  if (g_court.chain.rgba.empty()) return;
  // the rims: x of the hoops' middles, their height, radius; the net's length (NBAJAM_COURT_RIM)
  static const std::array<float, 4> rim = [] {
    std::array<float, 4> v = {38.1f, 13.45f, 1.0f, 2.1f};
    const std::string s = NbaEnv("NBAJAM_COURT_RIM");
    if (!s.empty()) std::sscanf(s.c_str(), "%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3]);
    return v;
  }();
  rex::graphics::ExternalLook look{};
  look = FxLook(VP, 0, 0, 1);
  look.albedo_rect[0] = (kChainX + 0.5f) / kAtlasW;
  look.albedo_rect[1] = (kChainY + 0.5f) / kAtlasH;
  look.albedo_rect[2] = (kChainW - 1.0f) / kAtlasW;
  look.albedo_rect[3] = (kChainH - 1.0f) / kAtlasH;
  look.opacity[0] = 0.999f;   // blended, by the picture's alpha
  look.opacity[1] = 1;
  scene.looks.push_back(look);
  const uint32_t chain = uint32_t(scene.looks.size() - 1);
  constexpr int kHooks = 12;
  constexpr float kPi = 3.14159265f, kWidth = 0.11f;
  auto strand = [&](const float p0[3], const float p1[3]) {
    const float d[3] = {p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]};
    const float mid[3] = {(p0[0] + p1[0]) / 2, (p0[1] + p1[1]) / 2, (p0[2] + p1[2]) / 2};
    const float e[3] = {eye[0] - mid[0], eye[1] - mid[1], eye[2] - mid[2]};
    float side[3] = {d[1] * e[2] - d[2] * e[1], d[2] * e[0] - d[0] * e[2], d[0] * e[1] - d[1] * e[0]};
    const float l = std::sqrt(side[0] * side[0] + side[1] * side[1] + side[2] * side[2]);
    if (l < 1e-6f) return;
    for (float& v : side) v *= kWidth / 2 / l;
    const float b[3] = {d[0] / 2, d[1] / 2, d[2] / 2};   // the picture's top at p0
    PutQuad(scene, chain, side, b, mid);
  };
  for (int hoop = -1; hoop <= 1; hoop += 2) {
    const float cx = float(hoop) * rim[0], top = rim[1], r = rim[2], len = rim[3];
    auto at = [&](float turn, float rr, float y, float out[3]) {   // turn: in hooks
      const float a = turn * 2 * kPi / kHooks;
      out[0] = cx + rr * std::cos(a);
      out[1] = y;
      out[2] = rr * std::sin(a);
    };
    for (int i = 0; i < kHooks; ++i) {
      float hook[3], left[3], right[3], low[3], low_next[3];
      at(float(i), r, top, hook);
      at(i - 0.5f, r * 0.84f, top - len * 0.5f, left);
      at(i + 0.5f, r * 0.84f, top - len * 0.5f, right);
      at(float(i), r * 0.66f, top - len, low);
      at(float(i + 1), r * 0.66f, top - len, low_next);
      strand(hook, left);
      strand(hook, right);
      strand(right, low);
      strand(right, low_next);
    }
  }
}

// On fire: who is, by the effect events of his HUD slot (effects.cpp), eased in and out; and a
// flicker (two sines, his own phase) to make the flames' light live
struct Burn {
  float level = 0;
  int kind = 1;   // 1 fire, 2 team fire
};
std::map<uint32_t, Burn> g_burn;
static const float kBurnColour[3][3] = {{0, 0, 0}, {1.0f, 0.42f, 0.08f}, {0.25f, 0.6f, 1.0f}};

static void BurnStep(const Seen& seen, const NbaLiveFx& fx) {
  for (int s = 0; s < seen.n; ++s) {
    const uint32_t skel = seen.skels[s].skeleton;
    const int dressed = DressedAt(skel);
    const int kind = fx.fire_look && dressed >= 0 ? NbaFxFireOf(g_dressed[dressed].stat_id) : 0;
    Burn& b = g_burn[skel];
    if (kind) b.kind = kind;
    b.level = kind ? std::min(1.0f, b.level + 0.08f) : std::max(0.0f, b.level - 0.03f);
  }
}

static float BurnFlicker(uint32_t skel) {
  const float t = float(NbaNowMs() % 1000000) / 1000.0f, ph = float(skel % 97) * 0.37f;
  return 0.8f + 0.2f * std::sin(t * 11.0f + ph) * std::sin(t * 6.3f + ph * 2.1f);
}

// Afterimages: each player's poses a few updates back, drawn additively as glowing outlines - the
// game's matcap's alpha is a ring at its edge (its rim mask), so a black body lit by two lights of
// the trail's colour lights only his silhouette's edges - and a soft glow where his head was (the
// heads are the game's photo cards). With the players (after them: they hide what's behind them).
static void TrailScene(rex::graphics::ExternalScene& scene, const float VP[16], const float V[16], const Seen& seen,
                       const NbaLiveFx& fx) {
  // the ghosts are older entries of the ring the shown one is in
  const ptrdiff_t at = &seen - g_seen;
  if (at < 0 || at >= kSeen) return;
  auto back = [&](int n) -> const Seen& { return g_seen[(int(at) - n + kSeen * 4) % kSeen]; };
  auto find = [](const Seen& s, uint32_t skeleton) -> const NbaLiveSkeleton* {
    for (int i = 0; i < s.n; ++i)
      if (s.skels[i].skeleton == skeleton) return &s.skels[i];
    return nullptr;
  };
  constexpr int kHips = 0, kHead = 16;
  // how much each player trails, eased in and out (lingering a little as he lands)
  static std::map<uint32_t, float> level;
  const NbaPlayerDraws* any = g_draws.empty() ? nullptr : &g_draws.begin()->second;
  for (int s = 0; s < seen.n; ++s) {
    const NbaLiveSkeleton& k = seen.skels[s];
    if (k.joints <= kHead) continue;
    const float* hips = k.p[kHips];
    float low = 1e9f;
    for (int j = 0; j < k.joints; ++j) low = std::min(low, k.p[j][1]);
    bool on = false;
    const Burn burn = g_burn.count(k.skeleton) ? g_burn[k.skeleton] : Burn();
    const bool burning = burn.level > 0.5f;   // on fire: trailing all the while, in the flames' colour
    const float* colour = burn.level > 0 ? kBurnColour[burn.kind] : fx.trail_colour;
    if (burning) {
      on = true;
    } else if (!fx.trails) {
    } else if (fx.trail_when == 0) {   // dunking: hips high, near a rim
      for (float rx : {-38.1f, 38.1f}) {
        const float dx = hips[0] - rx, dz = hips[2];
        on |= hips[1] > 8.0f && dx * dx + dz * dz < 16.0f * 16.0f;
      }
    } else if (fx.trail_when == 1) {   // off the floor
      on = low > 1.2f;
    } else if (const NbaLiveSkeleton* was = find(back(6), k.skeleton)) {   // fast
      const float dx = hips[0] - was->p[kHips][0], dz = hips[2] - was->p[kHips][2];
      on = dx * dx + dz * dz > 2.4f * 2.4f;
    }
    float& l = level[k.skeleton];
    l = on ? std::min(1.0f, l + 0.25f) : std::max(0.0f, l - 0.06f);
    if (l <= 0) continue;
    const int dressed = DressedAt(k.skeleton);
    const NbaPlayerDraws* own = dressed >= 0 ? DrawsOf(g_dressed[dressed]) : nullptr;
    int build = dressed >= 0 ? BuildOf(g_dressed[dressed].kit.build) : 0;
    const int ch_at = DressedAt(k.skeleton);
    const int ch = ch_at >= 0 ? CharacterOf(g_dressed[ch_at].who) : -1;
    if (!g_have_build[build]) build = 0;
    for (int g = 1; g <= fx.trail_count; ++g) {
      const NbaLiveSkeleton* ghost = find(back(g * fx.trail_gap), k.skeleton);
      if (!ghost || ghost->joints != k.joints) break;
      // not over him where he hasn't moved
      const float mx = ghost->p[kHips][0] - hips[0], my = ghost->p[kHips][1] - hips[1], mz = ghost->p[kHips][2] - hips[2];
      if (mx * mx + my * my + mz * mz < 1.2f * 1.2f) continue;
      const float fade = std::clamp(fx.trail_strength * l * 0.7f * (1 - float(g) / (fx.trail_count + 1)), 0.0f, 1.0f);
      if (fade <= 0.01f) continue;
      const int which = ghost->joints == 61 ? 1 : 0;
      Mat jm[61];
      for (int j = 0; j < ghost->joints; ++j) jm[j] = JointMatrix(*ghost, j);
      for (size_t pi = 0; pi < g_parts.size(); ++pi) {
        const Part& part = g_parts[pi];
        if (!Wanted(part, build, ch)) continue;
        const uint32_t first_matrix = uint32_t(scene.matrices.size() / 12);
        std::vector<Mat> bm(part.bones.size());
        PartMatrices(part, jm, ghost->joints, which, bm.data());
        for (const Mat& m : bm) scene.matrices.insert(scene.matrices.end(), &m.m[0][0], &m.m[0][0] + 12);
        static const float kBlack[3] = {0, 0, 0};
        rex::graphics::ExternalLook look{};
        FillLook(look, VP, V, int(part.role), dressed, own, any, kBlack);
        look.albedo_rect[0] = kWhiteU;   // a faint body of the colour, the edges bright
        look.albedo_rect[1] = kWhiteV;
        look.albedo_rect[2] = look.albedo_rect[3] = 0;
        for (int c = 0; c < 3; ++c) look.tint[c] = colour[c] * 0.12f;
        look.tint[3] = 1;
        // lights from the sides and above, in the lights' (view) space: the edges facing them glow
        const float dirs[2][4] = {{0.8f, 0.6f, 0, 0}, {-0.8f, 0.6f, 0, 0}};
        std::memcpy(look.light_dir, dirs, sizeof(dirs));
        for (int i = 0; i < 2; ++i)
          for (int c = 0; c < 4; ++c) look.light_colour[i][c] = c < 3 ? colour[c] * 1.6f : 0;
        look.opacity[0] = fade;   // added, by this much
        look.opacity[1] = 0;
        look.opacity[2] = 1;
        look.opacity[3] = 0;
        scene.looks.push_back(look);
        scene.items.push_back({g_model_parts[pi].first_index, g_model_parts[pi].index_count, first_matrix,
                               uint32_t(scene.looks.size() - 1)});
      }
      // the head: a soft round glow at the Head joint (where the photo card's middle shows)
      if (!g_court.blob.rgba.empty()) {
        rex::graphics::ExternalLook glow = FxLook(VP, float(kBlobX), float(kBlobY), float(kBlobSize));
        for (int c = 0; c < 3; ++c) glow.tint[c] = colour[c];
        glow.tint[3] = 1;
        glow.opacity[0] = fade * 0.35f;
        glow.opacity[1] = 1;
        glow.opacity[2] = 1;
        scene.looks.push_back(glow);
        const float* h = ghost->p[kHead];
        const float right[3] = {V[0], V[4], V[8]}, up[3] = {V[1], V[5], V[9]};   // the camera's
        constexpr float kR = 1.5f;
        const float a[3] = {right[0] * kR, right[1] * kR, right[2] * kR}, b[3] = {up[0] * kR, up[1] * kR, up[2] * kR};
        const float mid[3] = {h[0], h[1] + 0.1f, h[2]};
        PutQuad(scene, uint32_t(scene.looks.size() - 1), a, b, mid);
      }
    }
  }
}

// ---- particles: a pool simulated here, drawn as batches of quads (g_batch_first: 256 to an
// item, each on its own matrix), one look per colour step
//   embers  - off a player on fire: rising, swirling, white-hot to dark red (blue: team fire)
//   sparks  - streaks along their motion, falling and bouncing: off a burning player's feet, and
//             a burst at the rim when a player dunks
//   confetti - paper tumbling down after a dunk (or all the time), lit by how it faces
//   dust    - a ring of puffs spreading from where the dunker lands
enum PKind : uint8_t { kEmber, kSpark, kConfetti, kDust };
struct Particle {
  float p[3], v[3];
  float age = 0, life = 1, size = 0.2f;
  PKind kind = kEmber;
  uint8_t colour = 0;    // embers/sparks: 0 fire, 1 team fire; confetti: which of its colours
  float seed = 0;        // swirl and flutter phase
  float axis[3] = {0, 1, 0}, turn = 0, spin = 0;   // confetti's tumbling
};
std::vector<Particle> g_particles;
constexpr size_t kMaxParticles = 4096;

static float Rand01() {   // xorshift: no need for more
  static uint32_t s = 0x9E3779B9u;
  s ^= s << 13;
  s ^= s >> 17;
  s ^= s << 5;
  return float(s >> 8) / 16777216.0f;
}
static float RandIn(float lo, float hi) { return lo + (hi - lo) * Rand01(); }

static Particle& Emit(PKind kind) {
  if (g_particles.size() >= kMaxParticles) g_particles.erase(g_particles.begin());   // (the oldest)
  g_particles.emplace_back();
  Particle& q = g_particles.back();
  q.kind = kind;
  q.seed = RandIn(0, 6.2832f);
  return q;
}

static void BurstSparks(const float at[3], int n, uint8_t colour, float speed) {
  for (int i = 0; i < n; ++i) {
    Particle& q = Emit(kSpark);
    std::memcpy(q.p, at, sizeof(q.p));
    const float a = RandIn(0, 6.2832f), up = RandIn(-0.3f, 1.0f), s = speed * RandIn(0.4f, 1.0f);
    const float h = std::sqrt(std::max(0.0f, 1 - up * up));
    q.v[0] = std::cos(a) * h * s;
    q.v[1] = up * s;
    q.v[2] = std::sin(a) * h * s;
    q.life = RandIn(0.4f, 0.9f);
    q.size = RandIn(0.05f, 0.09f);
    q.colour = colour;
  }
}

static void BurstConfetti(const float at[3], int n, float spread) {
  for (int i = 0; i < n; ++i) {
    Particle& q = Emit(kConfetti);
    q.p[0] = at[0] + RandIn(-spread, spread);
    q.p[1] = at[1] + RandIn(-1, 2);
    q.p[2] = at[2] + RandIn(-spread, spread);
    q.v[0] = RandIn(-7, 7);
    q.v[1] = RandIn(2, 12);
    q.v[2] = RandIn(-7, 7);
    q.life = RandIn(5, 8);
    q.size = RandIn(0.16f, 0.24f);
    q.colour = uint8_t(Rand01() * 6) % 6;
    const float ax[3] = {RandIn(-1, 1), RandIn(-1, 1), RandIn(-1, 1)};
    const float l = std::sqrt(ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2]) + 1e-4f;
    for (int k = 0; k < 3; ++k) q.axis[k] = ax[k] / l;
    q.turn = RandIn(0, 6.2832f);
    q.spin = RandIn(5, 12) * (Rand01() < 0.5f ? -1 : 1);
  }
}

static void BurstDust(const float at[3], int n) {
  for (int i = 0; i < n; ++i) {
    Particle& q = Emit(kDust);
    const float a = 6.2832f * (i + RandIn(0, 0.8f)) / n, r = RandIn(0.3f, 0.9f), s = RandIn(5, 9);
    q.p[0] = at[0] + std::cos(a) * r;
    q.p[1] = RandIn(0.2f, 0.6f);
    q.p[2] = at[2] + std::sin(a) * r;
    q.v[0] = std::cos(a) * s;
    q.v[1] = RandIn(0.3f, 1.6f);
    q.v[2] = std::sin(a) * s;
    q.life = RandIn(0.9f, 1.5f);
    q.size = RandIn(0.7f, 1.1f);
    q.turn = RandIn(0, 6.2832f);
  }
}

// Who is dunking (up near a rim), to burst at the rim and again when he lands
struct DunkWatch {
  bool up = false;
  float rim_x = 0;
};
std::map<uint32_t, DunkWatch> g_dunks;

static void ParticlesStep(const Seen& seen, const NbaLiveFx& fx, float dt) {
  constexpr int kHips = 0;
  constexpr float kRimY = 13.45f, kRimX = 38.1f;
  const float amount = fx.particle_amount;
  static float carry_ember = 0, carry_spark = 0, carry_rain = 0;
  if (dt > 0) {
    for (int s = 0; s < seen.n; ++s) {
      const NbaLiveSkeleton& k = seen.skels[s];
      if (k.joints <= 16) continue;
      const float* hips = k.p[kHips];
      float low = 1e9f;
      int low_j = 0;
      for (int j = 0; j < k.joints; ++j)
        if (k.p[j][1] < low) low = k.p[j][1], low_j = j;
      // on fire: embers from all over him, sparks from his feet as he moves
      const auto b = g_burn.find(k.skeleton);
      if (b != g_burn.end() && b->second.level > 0) {
        const uint8_t colour = b->second.kind == 2 ? 1 : 0;
        carry_ember += 110 * amount * b->second.level * dt;
        for (; carry_ember >= 1; carry_ember -= 1) {
          Particle& q = Emit(kEmber);
          const float* at = k.p[int(Rand01() * k.joints) % k.joints];
          for (int c = 0; c < 3; ++c) q.p[c] = at[c] + RandIn(-0.35f, 0.35f);
          q.v[0] = RandIn(-1.2f, 1.2f);
          q.v[1] = RandIn(1.5f, 4.5f);
          q.v[2] = RandIn(-1.2f, 1.2f);
          q.life = RandIn(0.5f, 1.2f);
          q.size = RandIn(0.09f, 0.2f);
          q.colour = colour;
        }
        carry_spark += 18 * amount * b->second.level * dt;
        for (; carry_spark >= 1; carry_spark -= 1) {
          float at[3];
          std::memcpy(at, k.p[low_j], sizeof(at));
          at[1] = std::max(at[1], 0.15f);
          BurstSparks(at, 1, colour, 9);
        }
      }
      // dunks: up near a rim - sparks and confetti at the rim; landing - dust at his feet
      DunkWatch& d = g_dunks[k.skeleton];
      bool at_rim = false;
      for (float rx : {-kRimX, kRimX}) {
        const float dx = hips[0] - rx, dz = hips[2];
        if (hips[1] > 8.0f && dx * dx + dz * dz < 16.0f * 16.0f) at_rim = true, d.rim_x = rx;
      }
      if (at_rim && !d.up) {
        d.up = true;
        const float rim[3] = {d.rim_x - (d.rim_x > 0 ? 0.9f : -0.9f), kRimY, 0};
        const bool burning = b != g_burn.end() && b->second.level > 0.5f;
        BurstSparks(rim, int((burning ? 160 : 70) * amount), burning && b->second.kind == 2 ? 1 : 0, 16);
        if (fx.confetti == 1) {
          const float over[3] = {rim[0] - (d.rim_x > 0 ? 3.0f : -3.0f), kRimY + 6, 0};
          BurstConfetti(over, int(320 * amount), 5);
        }
      } else if (d.up && low < 0.6f && hips[1] < 6.0f) {
        d.up = false;
        if (fx.dust) {
          const float at[3] = {hips[0], 0, hips[2]};
          BurstDust(at, std::max(6, int(22 * amount)));
        }
      }
    }
    if (fx.confetti == 2) {   // falling all the time, over the court
      carry_rain += 45 * amount * dt;
      for (; carry_rain >= 1; carry_rain -= 1) {
        const float at[3] = {RandIn(-44, 44), 34, RandIn(-26, 26)};
        BurstConfetti(at, 1, 0);
        g_particles.back().v[1] = RandIn(-2, 0);
      }
    }
  }
  // move them
  static float t = 0;
  t += dt;
  for (Particle& q : g_particles) {
    q.age += dt;
    switch (q.kind) {
      case kEmber: {   // rising, slowing, swirling
        q.v[1] += 3.0f * dt;
        q.v[0] += std::sin(t * 6.0f + q.seed) * 9.0f * dt;
        q.v[2] += std::cos(t * 5.3f + q.seed * 1.7f) * 9.0f * dt;
        const float drag = std::exp(-2.2f * dt);
        for (float& v : q.v) v *= drag;
        break;
      }
      case kSpark: {   // falling, bouncing off the floor
        q.v[1] -= 30.0f * dt;
        if (q.p[1] < 0.05f && q.v[1] < 0) {
          q.p[1] = 0.05f;
          q.v[1] *= -0.35f;
          q.v[0] *= 0.6f;
          q.v[2] *= 0.6f;
        }
        break;
      }
      case kConfetti: {   // thrown up, then fluttering down slowly, tumbling
        q.v[1] -= 18.0f * dt;
        const float drag = std::exp(-2.6f * dt);
        for (float& v : q.v) v *= drag;
        q.v[0] += std::sin(t * 2.3f + q.seed) * 3.0f * dt;
        q.v[2] += std::cos(t * 1.9f + q.seed) * 3.0f * dt;
        q.turn += q.spin * dt;
        if (q.p[1] < 0.04f) {   // landed: lies there
          q.p[1] = 0.04f;
          q.v[0] = q.v[1] = q.v[2] = 0;
          q.spin = 0;
        }
        break;
      }
      case kDust: {   // spreading, slowing, growing
        const float drag = std::exp(-3.5f * dt);
        for (float& v : q.v) v *= drag;
        q.size += 1.4f * dt;
        break;
      }
    }
    for (int c = 0; c < 3; ++c) q.p[c] += q.v[c] * dt;
  }
  g_particles.erase(std::remove_if(g_particles.begin(), g_particles.end(),
                                   [](const Particle& q) { return q.age >= q.life; }),
                    g_particles.end());
}

// Quads to the scene, kBatch to an item: x along a, z along b, the middle at p
struct QuadAt {
  float a[3], b[3], p[3];
};
static void PutQuads(rex::graphics::ExternalScene& scene, uint32_t look, const std::vector<QuadAt>& quads) {
  for (size_t at = 0; at < quads.size(); at += kBatch) {
    const size_t n = std::min(kBatch, quads.size() - at);
    const uint32_t first_matrix = uint32_t(scene.matrices.size() / 12);
    for (size_t i = 0; i < n; ++i) {
      const QuadAt& q = quads[at + i];
      const float nrm[3] = {q.a[1] * q.b[2] - q.a[2] * q.b[1], q.a[2] * q.b[0] - q.a[0] * q.b[2],
                            q.a[0] * q.b[1] - q.a[1] * q.b[0]};
      const float m[12] = {q.a[0], nrm[0], q.b[0], q.p[0], q.a[1], nrm[1], q.b[1], q.p[1],
                           q.a[2], nrm[2], q.b[2], q.p[2]};
      scene.matrices.insert(scene.matrices.end(), m, m + 12);
    }
    scene.items.push_back({g_batch_first, uint32_t(6 * n), first_matrix, look});
  }
}

static void ParticleScene(rex::graphics::ExternalScene& scene, const float VP[16], const float V[16]) {
  if (g_particles.empty()) return;
  const float right[3] = {V[0], V[4], V[8]}, up[3] = {V[1], V[5], V[9]}, back[3] = {V[2], V[6], V[10]};
  const bool blob = !g_court.blob.rgba.empty();
  auto glow_look = [&](const float colour[3], float strength) {
    rex::graphics::ExternalLook look = blob ? FxLook(VP, float(kBlobX), float(kBlobY), float(kBlobSize))
                                            : FxLook(VP, float(kSmokeX), float(kSmokeY), float(kSmokeSize));
    for (int c = 0; c < 3; ++c) look.tint[c] = colour[c];
    look.tint[3] = 1;
    look.opacity[0] = strength;
    look.opacity[1] = 1;
    look.opacity[2] = 1;   // added
    scene.looks.push_back(look);
    return uint32_t(scene.looks.size() - 1);
  };
  static std::vector<QuadAt> bins[48];
  for (auto& b : bins) b.clear();
  // the colour steps: embers / sparks by age (4 each, fire then team fire), confetti by colour and
  // how much it faces the light (6 x 3), dust by how faded (4)
  static const float kEmberCol[2][4][3] = {
      {{1.0f, 0.92f, 0.65f}, {1.0f, 0.62f, 0.16f}, {1.0f, 0.32f, 0.05f}, {0.65f, 0.12f, 0.02f}},
      {{0.85f, 0.95f, 1.0f}, {0.45f, 0.78f, 1.0f}, {0.2f, 0.45f, 1.0f}, {0.1f, 0.18f, 0.6f}}};
  static const float kConfettiCol[6][3] = {{0.95f, 0.15f, 0.15f}, {1.0f, 0.8f, 0.1f}, {0.15f, 0.45f, 1.0f},
                                           {0.2f, 0.85f, 0.3f},   {0.95f, 0.95f, 0.95f}, {0.85f, 0.3f, 0.9f}};
  for (const Particle& q : g_particles) {
    const float f = q.age / q.life;   // 0..1 through its life
    const int step = std::min(3, int(f * 4));
    QuadAt o;
    std::memcpy(o.p, q.p, sizeof(o.p));
    switch (q.kind) {
      case kEmber: {
        const float s = q.size * (1 - 0.6f * f);
        for (int c = 0; c < 3; ++c) o.a[c] = right[c] * s, o.b[c] = up[c] * s;
        bins[q.colour * 4 + step].push_back(o);
        break;
      }
      case kSpark: {   // stretched along its motion (as seen), thin across it
        const float sp = std::sqrt(q.v[0] * q.v[0] + q.v[1] * q.v[1] + q.v[2] * q.v[2]) + 1e-4f;
        float d[3] = {q.v[0] / sp, q.v[1] / sp, q.v[2] / sp};
        float w[3] = {d[1] * back[2] - d[2] * back[1], d[2] * back[0] - d[0] * back[2], d[0] * back[1] - d[1] * back[0]};
        const float wl = std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
        if (wl < 1e-3f) {   // coming straight at the camera: a dot
          std::memcpy(w, right, sizeof(w));
          std::memcpy(d, up, sizeof(d));
        } else {
          for (float& c : w) c /= wl;
        }
        const float len = std::max(q.size, sp * 0.035f), wid = q.size * (1 - 0.5f * f);
        for (int c = 0; c < 3; ++c) o.a[c] = w[c] * wid, o.b[c] = d[c] * len;
        bins[8 + q.colour * 4 + step].push_back(o);
        break;
      }
      case kConfetti: {   // a small card, tumbling: its sides turned about its axis (Rodrigues)
        const float c = std::cos(q.turn), s = std::sin(q.turn), *k = q.axis;
        auto turn = [&](const float v[3], float out[3]) {
          const float kv = k[0] * v[0] + k[1] * v[1] + k[2] * v[2];
          const float x[3] = {k[1] * v[2] - k[2] * v[1], k[2] * v[0] - k[0] * v[2], k[0] * v[1] - k[1] * v[0]};
          for (int i = 0; i < 3; ++i) out[i] = v[i] * c + x[i] * s + k[i] * kv * (1 - c);
        };
        const float ax[3] = {q.size, 0, 0}, bz[3] = {0, 0, q.size * 0.6f};
        if (q.spin == 0) {   // lying on the floor
          std::memcpy(o.a, ax, sizeof(o.a));
          std::memcpy(o.b, bz, sizeof(o.b));
        } else {
          turn(ax, o.a);
          turn(bz, o.b);
        }
        // how it faces the camera: edge-on dark, flat-on bright
        const float n[3] = {o.a[1] * o.b[2] - o.a[2] * o.b[1], o.a[2] * o.b[0] - o.a[0] * o.b[2], o.a[0] * o.b[1] - o.a[1] * o.b[0]};
        const float nl = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]) + 1e-6f;
        const float facing = std::abs(n[0] * back[0] + n[1] * back[1] + n[2] * back[2]) / nl;
        const int shade = facing > 0.66f ? 2 : facing > 0.33f ? 1 : 0;
        bins[16 + q.colour * 3 + shade].push_back(o);
        break;
      }
      case kDust: {
        const float s = q.size, c = std::cos(q.turn), sn = std::sin(q.turn);
        for (int i = 0; i < 3; ++i) {
          o.a[i] = (c * right[i] + sn * up[i]) * s;
          o.b[i] = (-sn * right[i] + c * up[i]) * s;
        }
        bins[34 + step].push_back(o);
        break;
      }
    }
  }
  float light[3], rim;
  NbaLiveRenderLight(light, &rim);
  // confetti first (opaque), then the dust (blended), then what glows (added)
  for (int col = 0; col < 6; ++col)
    for (int shade = 0; shade < 3; ++shade) {
      const auto& b = bins[16 + col * 3 + shade];
      if (b.empty()) continue;
      rex::graphics::ExternalLook look = FxLook(VP, 0, 0, 1);
      look.albedo_rect[0] = kWhiteU;
      look.albedo_rect[1] = kWhiteV;
      look.albedo_rect[2] = look.albedo_rect[3] = 0;
      const float bright = (0.45f + 0.3f * shade) * 1.1f;
      for (int c = 0; c < 3; ++c) look.tint[c] = std::min(1.0f, kConfettiCol[col][c] * bright * (0.7f + 0.3f * light[c]));
      look.tint[3] = 1;
      look.opacity[0] = 1;
      look.opacity[1] = 0;
      scene.looks.push_back(look);
      PutQuads(scene, uint32_t(scene.looks.size() - 1), b);
    }
  for (int step = 0; step < 4; ++step) {
    const auto& b = bins[34 + step];
    if (b.empty()) continue;
    rex::graphics::ExternalLook look = FxLook(VP, float(kSmokeX), float(kSmokeY), float(kSmokeSize));
    const float dust[3] = {0.62f, 0.55f, 0.46f};
    for (int c = 0; c < 3; ++c) look.tint[c] = dust[c] * (0.75f + 0.25f * light[c]);
    look.tint[3] = 0.6f;
    look.opacity[0] = 0.5f * (1 - step / 4.0f);
    scene.looks.push_back(look);
    PutQuads(scene, uint32_t(scene.looks.size() - 1), b);
  }
  for (int i = 0; i < 16; ++i) {
    const auto& b = bins[i];
    if (b.empty()) continue;
    const int palette = (i % 8) / 4, step = i % 4;
    const float strength = i < 8 ? 0.9f - 0.15f * step : 1.0f - 0.2f * step;
    PutQuads(scene, glow_look(kEmberCol[palette][step], strength), b);
  }
}

// A look for something laid flat on the screen (clip x, y in -1..1): no camera, at a depth just
// short of the far plane's (the game's projection puts its far plane, ~1150 feet off, at 1), so
// everything in the world is in front.
static rex::graphics::ExternalLook ScreenLook(float x, float y, float w, float h) {
  rex::graphics::ExternalLook look{};
  for (int i = 0; i < 4; ++i) look.view_proj[i][i] = 1;
  for (int i = 0; i < 3; ++i) look.normal_to_light[i][i] = 1;
  look.albedo_rect[0] = x / kAtlasW;
  look.albedo_rect[1] = y / kAtlasH;
  look.albedo_rect[2] = w / kAtlasW;
  look.albedo_rect[3] = h / kAtlasH;
  look.matcap_rect[0] = kWhiteU;
  look.matcap_rect[1] = kWhiteV;
  look.opacity[0] = 1;
  return look;
}
// The screen rect x0..x1, y0 (bottom)..y1 (top) with that look, the picture's top at the top
static void ScreenQuad(rex::graphics::ExternalScene& scene, const rex::graphics::ExternalLook& look, float x0, float y0,
                       float x1, float y1, float depth) {
  scene.looks.push_back(look);
  const float a[3] = {(x1 - x0) / 2, 0, 0}, b[3] = {0, -(y1 - y0) / 2, 0}, mid[3] = {(x0 + x1) / 2, (y0 + y1) / 2, depth};
  PutQuad(scene, uint32_t(scene.looks.size() - 1), a, b, mid);
}

// Where a point on the floor (y = ground) straight ahead of the eye at distance r is on the screen
static float GroundAheadY(const float VP[16], const float eye[3], const float f[2], float r, float ground) {
  const float p[3] = {eye[0] + f[0] * r, ground, eye[2] + f[1] * r};
  const float y = p[0] * VP[1] + p[1] * VP[5] + p[2] * VP[9] + VP[13];
  const float w = p[0] * VP[3] + p[1] * VP[7] + p[2] * VP[11] + VP[15];
  return w > 1e-4f ? y / w : 2.0f;
}

// The painted floor: the neon court's grid on out to the horizon, as a wide lens would see it.
// The game's camera, zoomed far in, sees floor lines nearly parallel, meeting far above the
// screen; the 80s look is lines fanning out from a point on the horizon. So past the real grid
// (GridScene, which fades out by PaintedFloorFrom()) the same grid - same place, same spacing,
// scrolling with it - is drawn flat on the screen through a camera of our own: at the game
// camera's place and turn, level, its horizon on our sky's, and wider (the floor at the real
// grid's edge comes up some 0.3 of the screen under the horizon). Straight lines, a vanishing
// point for each way the grid runs.
float g_paint_from = 120;   // where (feet ahead) the painted floor begins: the real grid's reach
static float PaintedFloorFrom() { return g_paint_from; }

static void PaintedFloorScene(rex::graphics::ExternalScene& scene, const float P[16], const float eye[3],
                              const float f[2], const float r[2], float horizon, float depth) {
  const NbaLiveFx fx = NbaLiveRenderFx();
  // a wide lens (40 degrees and up, top to bottom) sees floor lines meet on its own: the real grid
  // then (PassScene)
  g_wide_lens = std::abs(P[5]) < 2.75f;
  if (!fx.neon || !fx.grid || fx.grid_opacity <= 0 || g_wide_lens) return;
  const float k = P[5] != 0 ? std::abs(P[0] / P[5]) : 0.5625f;   // the screen's height / width
  const float h = std::max(4.0f, eye[1] - fx.grid_height);        // the eye over the grid
  const float fv = kJoinUnder * g_join_u / h, fx_ = fv * k;       // our lens (y, x): the join row agrees
  const float bottom = g_horizon_y + 1.05f;                       // the screen's bottom, under the horizon
  const float u_near = fv * h / bottom, u_far = fv * h / 0.003f;  // its rows: from there to the horizon
  const float m = 1.1f / fx_;                                     // the screen's edges, v / u
  const float s_ = fx.grid_spacing, phase = std::fmod(g_grid_t * fx.grid_speed, 8 * s_);
  // the looks, by fade (eighths)
  float id[16] = {};
  for (int i = 0; i < 4; ++i) id[i * 5] = 1;
  uint32_t looks[9];
  for (uint32_t& l : looks) l = UINT32_MAX;
  auto look_for = [&](float fade) {
    const int step = std::clamp(int(std::lround(fade * 8)), 0, 8);
    if (step == 0) return UINT32_MAX;
    if (looks[step] == UINT32_MAX) {
      rex::graphics::ExternalLook look = GlowLook(id, fx.grid_colour, fx.grid_bright * step / 8.0f);
      look.opacity[0] = fx.grid_opacity;
      scene.looks.push_back(look);
      looks[step] = uint32_t(scene.looks.size() - 1);
    }
    return looks[step];
  };
  // a floor point (forward u, across v) to the screen
  auto to_screen = [&](float u, float v, float out[2]) {
    out[0] = fx_ * v / u;
    out[1] = horizon - fv * h / u;
  };
  // fades in from the painted floor's bottom (under the real grid) and out into the horizon's haze
  auto fade_at = [&](float u) {
    const float y = fv * h / u;   // how far under the horizon
    return Smooth01(0.003f, 0.07f, y);   // into the horizon's haze, right at it
  };
  // a glowing line on the screen, a width (in the screen's half-widths) across
  auto put = [&](uint32_t look, const float p0[2], const float p1[2], float w) {
    const float dx = p1[0] - p0[0], dy = (p1[1] - p0[1]) * k;   // square units
    const float l = std::sqrt(dx * dx + dy * dy);
    if (l < 1e-6f) return;
    const float a[3] = {-dy / l * w / 2, dx / l * w / 2 / k, 0};
    const float b[3] = {(p1[0] - p0[0]) / 2, (p1[1] - p0[1]) / 2, 0};
    const float mid[3] = {(p0[0] + p1[0]) / 2, (p0[1] + p1[1]) / 2, depth};
    PutQuad(scene, look, a, b, mid);
  };
  // one grid line: the world points c0 + t d, cut to the wedge the lens sees, in pieces by 1/u
  // (each its own width and fade)
  int crowd_cap = 512;
  auto gap_at = [&](float u, float away) {   // the lines' spacing on the screen at u ahead, half-widths
    return away * fx_ * s_ / u + (1 - away) * fv * h * s_ / (u * u) * k;
  };
  auto line = [&](float c0x, float c0z, float dx, float dz, int index, float away) {
    const float ex = c0x - eye[0], ez = c0z - eye[2];
    const float u0 = ex * f[0] + ez * f[1], u1 = dx * f[0] + dz * f[1];
    const float v0 = ex * r[0] + ez * r[1], v1 = dx * r[0] + dz * r[1];
    float lo = -1e9f, hi = 1e9f;
    auto keep = [&](float g0, float g1) {   // g0 + g1 t >= 0
      if (std::abs(g1) < 1e-9f) { if (g0 < 0) hi = lo - 1; return; }
      const float t = -g0 / g1;
      if (g1 > 0) lo = std::max(lo, t); else hi = std::min(hi, t);
    };
    keep(u0 - u_near, u1);
    keep(u_far - u0, -u1);
    keep(m * u0 - v0, m * u1 - v1);
    keep(m * u0 + v0, m * u1 + v1);
    if (!(hi > lo)) return;
    // judged where it's nearest: every 2nd, 4th... where they'd crowd (lines that only come into
    // view far off - and so all crowd to the vanishing point - mostly go)
    // how far this line holds out as they crowd: every line goes, then all but every 2nd, then
    // all but every 4th... - a line whose index is a multiple of L (a power of 2) is spaced, among
    // those left, L times the grid's spacing
    int L = 1;
    while (L < crowd_cap && ((index % (2 * L)) + 2 * L) % (2 * L) == 0) L *= 2;
    {
      const float u_lo = std::max(u_near, std::min(u0 + u1 * lo, u0 + u1 * hi));
      // lines running away from the eye that only come in far off, at the screen's sides: just
      // the sparse ones (they'd crowd to the vanishing point)
      if (away > 0.5f && u_lo > 4.0f * u_near && gap_at(u_lo, away) * L < 0.01f) return;
    }
    constexpr int kPieces = 10;
    // pieces even in 1/u (even on the screen, near enough)
    const float ua = u0 + u1 * lo, ub = u0 + u1 * hi;
    float prev_t = lo;
    for (int i = 1; i <= kPieces; ++i) {
      const float inv = 1 / ua + (1 / ub - 1 / ua) * i / kPieces;
      const float t = std::abs(u1) > 1e-6f ? (1 / inv - u0) / u1 : lo + (hi - lo) * i / kPieces;
      const float tm = (prev_t + t) / 2, um = u0 + u1 * tm;
      // and out as they crowd (thinner than they're apart, they'd shimmer into dots)
      const float dense = Smooth01(0.002f, 0.008f, gap_at(um, away) * L);
      const uint32_t look = look_for(fade_at(um) * dense);
      if (look != UINT32_MAX) {
        float p0[2], p1[2];
        to_screen(u0 + u1 * prev_t, v0 + v1 * prev_t, p0);
        to_screen(u0 + u1 * t, v0 + v1 * t, p1);
        put(look, p0, p1, std::max(0.0035f, 0.014f * u_near / um));
      }
      prev_t = t;
    }
  };
  // which lines: those crossing the wedge, every 2nd / 4th / 8th where they'd crowd
  float bx0 = 1e9f, bx1 = -1e9f, bz0 = 1e9f, bz1 = -1e9f;
  for (float u : {u_near, u_far})
    for (float sgn : {-1.0f, 1.0f}) {
      const float v = sgn * m * u, x = eye[0] + f[0] * u + r[0] * v, z = eye[2] + f[1] * u + r[1] * v;
      bx0 = std::min(bx0, x); bx1 = std::max(bx1, x); bz0 = std::min(bz0, z); bz1 = std::max(bz1, z);
    }
  const float fwd_z = std::abs(f[1]);   // how much the lines along z run away from the eye
  // (the wedge is a few thousand feet across far off: some hundreds of lines to look at)
  for (int i = int(std::floor((bz0 - phase) / s_)); i <= int(std::ceil((bz1 - phase) / s_)) ; ++i) {
    const float z = i * s_ + phase;
    line(0, z, 1, 0, i, 1 - fwd_z);
  }
  for (int i = int(std::floor(bx0 / s_)); i <= int(std::ceil(bx1 / s_)) ; ++i) {
    const float x = i * s_;
    line(x, 0, 0, 1, i, fwd_z);
  }
}

// The sky, flat on the screen behind everything. The game's camera is zoomed far in (some 16
// degrees top to bottom) and looks down: a sky out in the world would hardly show. So our floor
// ends where the horizon is in the screen's upper part - the grid runs out that far (g_horizon_r) -
// and the sky stands on that line, sized to the screen; across, it turns with the camera, the sun
// to the far side of the court (-z: across from the game's camera).
static void SkyScene(rex::graphics::ExternalScene& scene, const float VP[16], const float V[16], const float P[16],
                     const float eye[3], int sky) {
  if (g_sky_pics.sky != sky) return;   // its pictures aren't in the atlas yet
  // the camera's forward and right on the floor (row-vector view: its z axis is the eye's back)
  float f[2] = {-V[2], -V[10]}, r[2] = {V[0], V[8]};
  float fl = std::sqrt(f[0] * f[0] + f[1] * f[1]), rl = std::sqrt(r[0] * r[0] + r[1] * r[1]);
  if (fl < 0.05f) { f[0] = -r[1]; f[1] = r[0]; fl = rl; }   // looking straight down: forward is right turned
  if (fl < 1e-4f || rl < 1e-4f) return;
  f[0] /= fl; f[1] /= fl; r[0] /= rl; r[1] /= rl;
  // the floor's far edge: the distance whose point ahead is 3/4 up the screen (or as near as it
  // goes: looking up, the real horizon; looking well down, a near edge)
  const float ground = 0, want = 0.35f;
  float lo = 40, hi = 1000;   // (inside the game's far plane)
  if (GroundAheadY(VP, eye, f, hi, ground) < want) lo = hi;
  else if (GroundAheadY(VP, eye, f, lo, ground) > want) hi = lo;
  for (int i = 0; i < 24 && hi - lo > 0.5f; ++i) {
    const float m = (lo + hi) / 2;
    (GroundAheadY(VP, eye, f, m, ground) < want ? lo : hi) = m;
  }
  g_horizon_r = (lo + hi) / 2;
  const float horizon = GroundAheadY(VP, eye, f, g_horizon_r, ground);
  g_horizon_f[0] = f[0];
  g_horizon_f[1] = f[1];
  g_horizon_rt[0] = r[0];
  g_horizon_rt[1] = r[1];
  {
    static uint64_t logged = 0;
    if (NbaNowMs() - logged > 5000) {
      logged = NbaNowMs();
      REXLOG_INFO("live render: sky {} - the floor runs {:.0f} out, its edge at screen y {:.2f}", sky, g_horizon_r, horizon);
    }
  }
  // the pictures' pixels on the screen: the sky's part above its horizon 0.45 of the screen's
  // height, square pixels (P[0] / P[5] = height / width)
  const float py = 0.9f / kSkyHorizon, px = py * (P[5] != 0 ? std::abs(P[0] / P[5]) : 0.5625f);
  // across: the sun's way (-z) by its angle from the forward, a screen's worth per lens width
  const float s[2] = {0, -1};
  const float angle = std::atan2(s[0] * r[0] + s[1] * r[1], s[0] * f[0] + s[1] * f[1]);
  const float sun_x = angle * std::abs(P[0]);
  const float W = kSkyW * px;
  float d = 0.99999f;   // each layer a hair nearer than the last (the later ones pass the depth test)
  auto across = [&](float x0, float y0, float h_px, float atlas_x, float atlas_y, bool blended, float y_top) {
    // copies of a seamless strip side by side, over the screen's width
    const float first = sun_x - W / 2 - std::ceil((sun_x - W / 2 + 1) / W) * W;
    (void)x0;
    for (float x = first; x < 1.0f; x += W) {
      rex::graphics::ExternalLook look = ScreenLook(atlas_x + 0.5f, atlas_y + 0.5f, kSkyW - 1.0f, h_px - 1.0f);
      if (blended) { look.opacity[0] = 0.999f; look.opacity[1] = 1; }   // by the picture's alpha
      ScreenQuad(scene, look, x, y0, x + W, y_top, d);
    }
  };
  // the sky above the horizon, and its top row on up past the screen's top
  const float sky_top = horizon + kSkyHorizon * py;
  across(0, horizon, float(kSkyHorizon), float(kSkyX), float(kSkyY), false, sky_top);
  {
    rex::graphics::ExternalLook look = ScreenLook(kSkyX + 0.5f, kSkyY + 0.5f, kSkyW - 1.0f, 0.0f);
    ScreenQuad(scene, look, -3, sky_top, 3, std::max(sky_top, 3.0f), d);
  }
  d -= 1e-6f;
  // the sun on the horizon, a third of it below
  if (g_sky_pics.has_sun) {
    const float size = kSunSize * 0.62f, half_x = size * px / 2, half_y = size * py / 2;
    const float cy = horizon + (sky == 2 ? 0.12f * size * py : 0.55f * size * py);
    rex::graphics::ExternalLook look = ScreenLook(kSunX + 0.5f, kSunY + 0.5f, kSunSize - 1.0f, kSunSize - 1.0f);
    look.opacity[0] = 0.999f;
    look.opacity[1] = 1;   // by the picture's alpha
    ScreenQuad(scene, look, sun_x - half_x, cy - half_y, sun_x + half_x, cy + half_y, d);
    d -= 1e-6f;
  }
  // the skyline standing on the horizon, over the sun
  if (g_sky_pics.has_ridge) {
    across(0, horizon, float(kRidgeH), float(kRidgeX), float(kRidgeY), true, horizon + kRidgeH * py);
    d -= 1e-6f;
  }
  // the ground's haze below the horizon (over the sun's foot), its last row on down
  const float ground_bottom = horizon - (kSkyH - kSkyHorizon) * py;
  across(0, ground_bottom, float(kSkyH - kSkyHorizon), float(kSkyX), float(kSkyY + kSkyHorizon), false, horizon);
  {
    rex::graphics::ExternalLook look = ScreenLook(kSkyX + 0.5f, kSkyY + kSkyH - 1.0f, kSkyW - 1.0f, 0.0f);
    ScreenQuad(scene, look, -3, std::min(ground_bottom, -3.0f), 3, ground_bottom, d);
  }
  d -= 1e-6f;
  // the neon court's grid on to the horizon, through our own wide lens; the two floors agree on
  // the join row (kJoinUnder under the horizon): the distance ahead the game's camera puts there
  {
    const float want_j = horizon - kJoinUnder;
    float a = 5, b = g_horizon_r;
    for (int i = 0; i < 24 && b - a > 0.25f; ++i) {
      const float mm = (a + b) / 2;
      (GroundAheadY(VP, eye, f, mm, ground) < want_j ? a : b) = mm;
    }
    g_join_u = (a + b) / 2;
    g_horizon_y = horizon;
  }
  g_paint_from = g_horizon_r;
  PaintedFloorScene(scene, P, eye, f, r, horizon, d);
}

// A glowing line on the floor plane y, from (x0, z0) to (x1, z1), a width across
static void GlowLine(rex::graphics::ExternalScene& scene, uint32_t look, float x0, float z0, float x1, float z1, float y,
                     float width) {
  const float dx = x1 - x0, dz = z1 - z0, l = std::sqrt(dx * dx + dz * dz);
  if (l < 1e-4f) return;
  // the picture's glow is across its x: a across, b along
  const float a[3] = {-dz / l * width / 2, 0, dx / l * width / 2}, b[3] = {dx / 2, 0, dz / 2};
  const float mid[3] = {(x0 + x1) / 2, y, (z0 + z1) / 2};
  PutQuad(scene, look, a, b, mid);
}
static rex::graphics::ExternalLook GlowLook(const float VP[16], const float colour[3], float strength) {
  rex::graphics::ExternalLook look = FxLook(VP, float(kLineX), float(kLineY), float(kGlowSize));
  for (int k = 0; k < 3; ++k) look.tint[k] = colour[k] * strength;
  look.tint[3] = 1;
  look.opacity[0] = 1;
  look.opacity[2] = 1;   // added
  return look;
}

// The neon court's lines: the game's court (as the street court paints it) in glowing tubes
static void NeonLinesScene(rex::graphics::ExternalScene& scene, const float VP[16], const NbaLiveFx& fx) {
  scene.looks.push_back(GlowLook(VP, fx.neon_line_colour, 1.4f));
  const uint32_t look = uint32_t(scene.looks.size() - 1);
  CourtLines([&](float x0, float z0, float x1, float z1) { GlowLine(scene, look, x0, z0, x1, z1, 0.05f, 1.1f); });
}

// The grid: glowing lines both ways on the plane at its height - over the court and a little round
// it, or on the neon court round the eye, fading out partway to the horizon, where the painted
// floor (PaintedFloorScene) takes over. Far off, lines thin out (every 2nd, 4th, 8th) and get
// wider (to stay a pixel or more). The lines across the court's length scroll toward the game's
// camera (+z) if asked: the highway.
static void GridScene(rex::graphics::ExternalScene& scene, const float VP[16], const NbaLiveFx& fx, const float eye[3]) {
  static uint64_t last = 0;
  const uint64_t now = NbaNowMs();
  g_grid_t += last ? std::min(0.1f, (now - last) / 1000.0f) : 0.0f;
  last = now;
  const float t = g_grid_t;
  const float s = fx.grid_spacing, y = fx.grid_height + 0.04f;
  const bool bent = false;   // (the bend toward our horizon, kept for a look back: the painted floor now)
  const bool round_eye = fx.neon;
  const float R = g_horizon_r, f[2] = {g_horizon_f[0], g_horizon_f[1]}, rt[2] = {g_horizon_rt[0], g_horizon_rt[1]};
  const float u0 = std::min(0.6f * R, std::max(30.0f, R - 60.0f)), S = std::max(10.0f, R - u0);
  // the world the lines are cut to: round the eye far enough (bent) to come close to the horizon,
  // or over the court
  const float extent = round_eye ? std::max(60.0f, PaintedFloorFrom()) : 70.0f;
  const float cx = round_eye ? eye[0] : 0.0f, cz = round_eye ? eye[2] : 0.0f;
  uint32_t looks[9];
  for (uint32_t& l : looks) l = UINT32_MAX;
  auto look_for = [&](float fade) {
    const int step = std::clamp(int(std::lround(fade * 8)), 0, 8);
    if (step == 0) return UINT32_MAX;
    if (looks[step] == UINT32_MAX) {
      scene.looks.push_back(GlowLook(VP, fx.grid_colour, fx.grid_bright * step / 8.0f));
      looks[step] = uint32_t(scene.looks.size() - 1);
    }
    return looks[step];
  };
  // a world point on the grid to where it's drawn, and how far toward the horizon it is (0..1)
  auto bend = [&](float x, float z, float out[2]) {
    out[0] = x;
    out[1] = z;
    if (!bent) return 0.0f;
    const float dx = x - eye[0], dz = z - eye[2];
    const float u = dx * f[0] + dz * f[1], v = dx * rt[0] + dz * rt[1];
    if (u <= u0) return 0.0f;
    const float th = std::tanh((u - u0) / S);
    const float u2 = u0 + S * th, v2 = v * (1 - th * th);
    out[0] = eye[0] + f[0] * u2 + rt[0] * v2;
    out[1] = eye[2] + f[1] * u2 + rt[1] * v2;
    return th;
  };
  auto dist = [&](float x, float z) {
    const float dx = x - eye[0], dy = y - eye[1], dz = z - eye[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
  };
  // a line along x (at z = c) or along z (at x = c), cut to the extent round the middle, in pieces
  // short enough to bend smoothly and that lengthen with distance
  auto line = [&](bool along_x, float c) {
    const float off = c - (along_x ? cz : cx);
    if (std::abs(off) >= extent) return;
    const float half = std::sqrt(extent * extent - off * off);
    const float mid = along_x ? cx : cz;
    const float nearest = std::clamp(along_x ? eye[0] : eye[2], mid - half, mid + half);
    for (int dir = -1; dir <= 1; dir += 2) {
      float at = nearest;
      const float end = dir < 0 ? mid - half : mid + half;
      for (int guard = 0; guard < 96 && (dir < 0 ? at > end + 0.01f : at < end - 0.01f); ++guard) {
        const float px = along_x ? at : c, pz = along_x ? c : at;
        float len = std::max(8.0f, dist(px, pz) * 0.3f);
        if (bent) {   // in the bend: by how fast it closes up there
          const float u = (px - eye[0]) * f[0] + (pz - eye[2]) * f[1];
          if (u > u0) len = std::min(len, 0.3f * S * std::pow(std::cosh(std::min(6.0f, (u - u0) / S)), 2.0f));
        }
        const float next = dir < 0 ? std::max(end, at - len) : std::min(end, at + len);
        float a[2], b[2];
        const float ta = bend(along_x ? at : c, along_x ? c : at, a);
        const float tb = bend(along_x ? next : c, along_x ? c : next, b);
        const float dm = dist((a[0] + b[0]) / 2, (a[1] + b[1]) / 2);
        const float th = std::max(ta, tb);
        float fade;
        if (bent) {
          fade = 1 - Smooth01(0.75f, 0.995f, th);
        } else if (round_eye && g_wide_lens) {   // out to the horizon, fading into its haze
          fade = 1 - Smooth01(0.5f * extent, extent, std::hypot((a[0] + b[0]) / 2 - cx, (a[1] + b[1]) / 2 - cz));
        } else if (round_eye) {   // out by the screen row: gone by the join with the painted floor
          const float mx = (a[0] + b[0]) / 2, mz = (a[1] + b[1]) / 2;
          const float sy = mx * VP[1] + y * VP[5] + mz * VP[9] + VP[13], sw = mx * VP[3] + y * VP[7] + mz * VP[11] + VP[15];
          const float under = sw > 1e-4f ? g_horizon_y - sy / sw : 0.0f;
          fade = Smooth01(kJoinUnder - 0.08f, kJoinUnder + 0.12f, under);
        } else {
          fade = 1 - Smooth01(0.8f * extent, extent, std::hypot((a[0] + b[0]) / 2 - cx, (a[1] + b[1]) / 2 - cz));
        }
        const uint32_t look = look_for(fade);
        if (look != UINT32_MAX) GlowLine(scene, look, a[0], a[1], b[0], b[1], y, 0.55f * std::max(1.0f, dm / 30.0f));
        at = next;
      }
    }
  };
  auto lod = [&](float off) { return std::abs(off) < 90 ? 1 : std::abs(off) < 180 ? 2 : std::abs(off) < 360 ? 4 : 8; };
  const float phase = std::fmod(t * fx.grid_speed, 8 * s);
  for (int k = int(std::floor((cz - extent - phase) / s)); k <= int(std::ceil((cz + extent - phase) / s)); ++k) {
    const float z = k * s + phase;
    if (((k % 8) + 8) % lod(z - eye[2]) == 0) line(true, z);
  }
  for (int k = int(std::floor((cx - extent) / s)); k <= int(std::ceil((cx + extent) / s)); ++k) {
    const float x = k * s;
    if (((k % 8) + 8) % lod(x - eye[0]) == 0) line(false, x);
  }
}

// The scene's players again, at the game's own player draw (draw_hook, the GPU thread): the scene
// is made on the UI thread, somewhere in the game's frame - its poses and camera can be a frame off
// the heads and arena the game is drawing now. There, the draw's own view-projection (c196..c199)
// goes in each look made with the scene's, and each body takes the newest finished pose.
void NbaLiveRenderAtPlayers(const uint32_t* registers) {
  static const bool on = NbaEnv("NBAJAM_LIVE_REPOSE") != "0";
  if (!on || !g_mesh_live) return;
  std::shared_ptr<const rex::graphics::ExternalScene> base;
  std::vector<Repose> repose;
  float vp_was[16];
  {
    std::lock_guard<std::mutex> g(g_repose_lock);
    base = g_repose_base;
    repose = g_repose;
    std::memcpy(vp_was, g_repose_vp, sizeof(vp_was));
  }
  if (!base) return;
  float vp[16];
  std::memcpy(vp, registers + 0x4000 + 196 * 4, sizeof(vp));
  bool vp_ok = vp[0] != 0;
  for (float f : vp) vp_ok = vp_ok && std::isfinite(f);
  auto scene = std::make_shared<rex::graphics::ExternalScene>(*base);
  if (vp_ok)
    for (rex::graphics::ExternalLook& look : scene->looks)
      if (std::memcmp(look.view_proj, vp_was, sizeof(vp_was)) == 0) std::memcpy(look.view_proj, vp, sizeof(vp));
  NbaLiveSkeleton k;
  for (const Repose& r : repose) {
    if (!NbaLiveNewestPose(r.skeleton, &k) || k.joints != r.joints) continue;
    const int which = k.joints == 61 ? 1 : 0;
    Mat jm[61];
    for (int j = 0; j < k.joints; ++j) jm[j] = JointMatrix(k, j);
    for (const auto& [pi, first] : r.parts) {
      const Part& part = g_parts[pi];
      std::vector<Mat> bm(part.bones.size());
      PartMatrices(part, jm, k.joints, which, bm.data());
      for (size_t b = 0; b < bm.size(); ++b)
        std::memcpy(&scene->matrices[(first + b) * 12], &bm[b].m[0][0], 12 * sizeof(float));
    }
  }
  rex::graphics::SetExternalScene(std::move(scene));
}

// An effect's looks from `from` on made see-through by k (the opacity scales the blend - added
// ones too - and an opaque look under 1 is blended); the shadows' are left
static void FadeLooks(rex::graphics::ExternalScene& scene, size_t from, float k) {
  if (k >= 0.999f) return;
  for (size_t i = from; i < scene.looks.size(); ++i) {
    float* o = scene.looks[i].opacity;
    if (o[3] > 0.5f) continue;
    o[0] = std::min(o[0], 0.999f) * k;
  }
}

static void PassSceneBody(const Seen& seen);
// Hitches: a frame more than 40 ms after the last, or our own scene taking more than 6 ms,
// logged (NBAJAM_HITCH_LOG=1) - to tell what a stutter lines up with.
static void PassScene(const Seen& seen) {
  static const bool log = NbaEnvOn("NBAJAM_HITCH_LOG");
  if (!log) return PassSceneBody(seen);
  using Clk = std::chrono::steady_clock;
  static Clk::time_point last{};
  const Clk::time_point t0 = Clk::now();
  PassSceneBody(seen);
  const Clk::time_point t1 = Clk::now();
  const double gap = last.time_since_epoch().count() ? std::chrono::duration<double, std::milli>(t0 - last).count() : 0;
  const double own = std::chrono::duration<double, std::milli>(t1 - t0).count();
  last = t0;
  if (gap > 40.0 || own > 6.0) REXLOG_INFO("hitch: frame gap {:.1f} ms, our scene {:.1f} ms", gap, own);
}

static void PassSceneBody(const Seen& seen) {
  if (g_model_parts.size() != g_parts.size()) SendModel();
  float VP[16];   // row-vector: clip = [p 1] V P
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c)
      VP[r * 4 + c] = seen.V[r * 4] * seen.P[c] + seen.V[r * 4 + 1] * seen.P[4 + c] + seen.V[r * 4 + 2] * seen.P[8 + c] +
                      seen.V[r * 4 + 3] * seen.P[12 + c];
  const NbaPlayerDraws* any = g_draws.empty() ? nullptr : &g_draws.begin()->second;
  static const float kFlat[3][3] = {{0.55f, 0.38f, 0.28f}, {0.85f, 0.85f, 0.88f}, {0.15f, 0.15f, 0.17f}};
  static const float kJersey[2][3] = {{0.12f, 0.35f, 0.85f}, {0.9f, 0.9f, 0.92f}};
  auto scene = std::make_shared<rex::graphics::ExternalScene>();
  // The street court first: drawn before the game's world in each screen tile (draw_hook)
  if (NbaLiveStreetCourt()) {   // the camera: p_view = p R + t (row-vector), so the eye is -t R^T
    float eye[3];
    for (int k = 0; k < 3; ++k)
      eye[k] = -(seen.V[12] * seen.V[k * 4] + seen.V[13] * seen.V[k * 4 + 1] + seen.V[14] * seen.V[k * 4 + 2]);
    CourtScene(*scene, VP, seen.V, seen.P, eye);
    if (!NbaLiveNeonCourt()) BlobScene(*scene, VP, seen.skels, seen.n);
  }
  scene->first_count = uint32_t(scene->items.size());
  // the afterimages before the players: added, not written - each player's body, drawn after,
  // covers his own ghosts where they're behind it
  const NbaLiveFx fx_now = NbaLiveRenderFx();
  BurnStep(seen, fx_now);
  if (fx_now.trails || fx_now.fire_look) {
    const size_t from = scene->looks.size();
    TrailScene(*scene, VP, seen.V, seen, fx_now);
    FadeLooks(*scene, from, fx_now.trail_opacity);
  }
  const size_t players_begin = scene->items.size();
  std::vector<Repose> repose;
  {
    bool all = seen.n > 0;
    for (int s = 0; s < seen.n && all; ++s) {
      const int dressed = DressedAt(seen.skels[s].skeleton);
      all = dressed >= 0 && g_dressed[dressed].have;
    }
    g_all_dressed = all;
  }
  for (int s = 0; s < seen.n && g_all_dressed; ++s) {
    const NbaLiveSkeleton& k = seen.skels[s];
    const int which = k.joints == 61 ? 1 : 0;
    const int dressed = DressedAt(k.skeleton);
    const NbaPlayerDraws* own = dressed >= 0 ? DrawsOf(g_dressed[dressed]) : nullptr;
    Mat jm[61];
    for (int j = 0; j < k.joints; ++j) jm[j] = JointMatrix(k, j);
    int build = dressed >= 0 ? BuildOf(g_dressed[dressed].kit.build) : 0;
    const int ch_at = DressedAt(k.skeleton);
    const int ch = ch_at >= 0 ? CharacterOf(g_dressed[ch_at].who) : -1;
    if (!g_have_build[build]) build = 0;
    repose.push_back({k.skeleton, k.joints, {}});
    for (size_t pi = 0; pi < g_parts.size(); ++pi) {
      const Part& part = g_parts[pi];
      if (!Wanted(part, build, ch)) continue;
      const uint32_t first_matrix = uint32_t(scene->matrices.size() / 12);
      repose.back().parts.push_back({pi, first_matrix});
      {
        std::vector<Mat> bm(part.bones.size());
        PartMatrices(part, jm, k.joints, which, bm.data());
        for (const Mat& m : bm) scene->matrices.insert(scene->matrices.end(), &m.m[0][0], &m.m[0][0] + 12);
      }
      float flat[3];
      static const float kWhite[3] = {0.8f, 0.8f, 0.8f};
      std::memcpy(flat, part.role == 1 ? kJersey[s & 1] : part.role > 2 ? kWhite : kFlat[part.role], sizeof(flat));
      if (part.role == 0 && dressed >= 0) std::memcpy(flat, g_dressed[dressed].skin, sizeof(flat));
      rex::graphics::ExternalLook look{};
      FillLook(look, VP, seen.V, int(part.role), dressed, own, any, flat);
      if (const auto b = g_burn.find(k.skeleton); b != g_burn.end() && b->second.level > 0) {
        // on fire: the flames' light on his edges (the lights go through the matcap's rim mask),
        // flickering, and a little of their colour over him (the game's own flash if stronger)
        const float* c = kBurnColour[b->second.kind];
        const float f = b->second.level * BurnFlicker(k.skeleton);
        for (int i = 0; i < 2; ++i)
          for (int ch = 0; ch < 3; ++ch) look.light_colour[i][ch] += c[ch] * 1.5f * f;
        const float heat = 0.16f * f;
        if (look.tint[3] < heat) {
          for (int ch = 0; ch < 3; ++ch) look.tint[ch] = c[ch];
          look.tint[3] = heat;
        }
      }
      scene->looks.push_back(look);
      scene->items.push_back({g_model_parts[pi].first_index, g_model_parts[pi].index_count, first_matrix,
                              uint32_t(scene->looks.size() - 1)});
    }
  }
  {   // the shadows: with the players (after them: blended), before anything late
    const NbaLiveFx fx = NbaLiveRenderFx();
    if (fx.shadows && fx.shadow_strength > 0) ShadowScene(*scene, VP, fx, players_begin, scene->items.size());
  }
  {   // the particles: with the players (their depth tests them), after the shadows
    static uint64_t last = 0;
    const uint64_t now = NbaNowMs();
    const float dt = last ? std::min(0.1f, (now - last) / 1000.0f) : 0.0f;
    last = now;
    if (fx_now.particles) {
      ParticlesStep(seen, fx_now, dt);
      const size_t from = scene->looks.size();
      ParticleScene(*scene, VP, seen.V);
      FadeLooks(*scene, from, fx_now.particle_opacity);
    } else {
      g_particles.clear();
    }
  }
  // The show is late, after all the game's 3D world but its heads (draw_hook): the lasers just
  // before the heads (whose pictures cover the beams behind them), the smoke just after (fogging
  // them as it fogs the bodies)
  scene->late_from = uint32_t(scene->items.size());
  if (NbaLiveStreetCourt() && !NbaLiveNeonCourt()) {   // the chain nets: over the game's world, before the show
    float eye[3];
    for (int k = 0; k < 3; ++k)
      eye[k] = -(seen.V[12] * seen.V[k * 4] + seen.V[13] * seen.V[k * 4 + 1] + seen.V[14] * seen.V[k * 4 + 2]);
    NetScene(*scene, VP, eye);
  }
  {   // the grid: late, so the players' depth cuts it (raised, it runs through their legs)
    const NbaLiveFx fx = NbaLiveRenderFx();
    float eye[3];
    for (int k = 0; k < 3; ++k)
      eye[k] = -(seen.V[12] * seen.V[k * 4] + seen.V[13] * seen.V[k * 4 + 1] + seen.V[14] * seen.V[k * 4 + 2]);
    if (fx.grid && (!fx.neon || g_wide_lens)) {   // (the neon court's is painted, but for a wide lens: SkyScene)
      const size_t from = scene->looks.size();
      GridScene(*scene, VP, fx, eye);
      FadeLooks(*scene, from, fx.grid_opacity);
    }
  }
  {   // the show: the lasers (added, any order), then the smoke (blended far to near)
    const NbaLiveFx fx = NbaLiveRenderFx();
    static uint64_t last = 0;
    const uint64_t now = NbaNowMs();
    const float dt = last ? std::min(0.1f, (now - last) / 1000.0f) : 0.0f;
    last = now;
    // the camera: p_view = p R + t (row-vector), so the eye is -t R^T
    float eye[3];
    for (int k = 0; k < 3; ++k)
      eye[k] = -(seen.V[12] * seen.V[k * 4] + seen.V[13] * seen.V[k * 4 + 1] + seen.V[14] * seen.V[k * 4 + 2]);
    if (fx.lasers) {
      const size_t from = scene->looks.size();
      LaserScene(*scene, VP, fx, eye, dt);
      FadeLooks(*scene, from, fx.laser_opacity);
    }
    scene->last_from = uint32_t(scene->items.size());
    if (fx.smoke) {
      const size_t from = scene->looks.size();
      SmokeScene(*scene, VP, seen.V, fx, eye, dt);
      FadeLooks(*scene, from, fx.smoke_opacity);
    }
  }
  {
    std::lock_guard<std::mutex> g(g_repose_lock);
    g_repose_base = scene;
    g_repose = std::move(repose);
    std::memcpy(g_repose_vp, VP, sizeof(VP));
  }
  rex::graphics::SetExternalScene(std::move(scene));
  g_mesh_live = true;
  static uint64_t logged = 0;
  if (NbaNowMs() - logged > 5000) {
    logged = NbaNowMs();
    REXLOG_INFO("live render: {} skeletons to the game's pass (posed on the GPU; {} with their draws' lighting)",
                seen.n, g_draws.size());
  }
}

// The players as one draw saw them; tint (not 0): one flat colour instead
static void DrawPoses(const Seen& seen, ImU32 tint) {
  if (!seen.ok || !seen.n) return;
  if (InPass() && !tint) {
    PassScene(seen);
    return;
  }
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
  const ImVec2 white = textured ? ImVec2(kWhiteU, kWhiteV) : ImGui::GetFontTexUvWhitePixel();
  for (int s = 0; s < n; ++s) {
    const NbaLiveSkeleton& k = skels[s];
    const int which = k.joints == 61 ? 1 : 0;
    const int dressed = textured && !tint ? DressedAt(k.skeleton) : -1;
    Mat jm[61];
    for (int j = 0; j < k.joints; ++j) jm[j] = JointMatrix(k, j);
    // his build's body, jersey and shoes (average until his kit is known, or if the file lacks it)
    int build = dressed >= 0 ? BuildOf(g_dressed[dressed].kit.build) : 0;
    const int ch_at = DressedAt(k.skeleton);
    const int ch = ch_at >= 0 ? CharacterOf(g_dressed[ch_at].who) : -1;
    if (!g_have_build[build]) build = 0;
    for (const Part& part : g_parts) {
      if (!Wanted(part, build, ch)) continue;
      std::vector<Mat> bm(part.bones.size());
      PartMatrices(part, jm, k.joints, which, bm.data());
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
        v0 = float(part.role == 1 ? kJerseyY : kShoesY) / kAtlasH;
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
