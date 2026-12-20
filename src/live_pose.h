// NBA JAM: On Fire Edition - the players' live world-space skeletons. See live_pose.cpp.

#pragma once

#include <cstdint>
#include <vector>

// From the pose hook (src/pose_probe.cpp, every frame): a skeleton object and its joint count.
void NbaLivePoseSeen(uint32_t skeleton, uint32_t joints);
// ...and once the pose is written: kept for the renderer, then hidden from the game if asked.
void NbaLivePoseDone(uint32_t skeleton);
// The skeleton being posed on the calling thread just now, 0 if none.
uint32_t NbaLivePosing();
// A dunk or alley-oop animation playing (src/anim_probe.cpp): the latest seen in the last
// `within_ms` - its skeleton (0 if it wasn't seen being posed), kind (1 dunk, 2 alley-oop) and
// name. False if none.
// How many dunks (and alley-oops) have started so far.
uint32_t NbaDunkCount();
bool NbaDunkClipPlaying(uint64_t within_ms, uint32_t* skeleton, int* kind, const char** name);

// Hide the game's own players (their poses lose all size once we've kept them).
void NbaLivePoseHide(bool hide);


// One player's pose as the game draws it this frame (court units; y up).
struct NbaLivePose {
  uint32_t player = 0;      // the named player object
  float hips[3] = {};
  float head[3] = {};       // the Head joint (base of the head)
  float head_fwd[3] = {};   // out of the face
  float head_up[3] = {};    // top of the head
  float facing[2] = {};     // the body's facing on the floor (x, z), unit length; 0 0 if lying flat
};

// The named player (of `players`, the non-reflection player objects) whose hips are nearest
// (x, y, z), within `within` court units. False when none has a skeleton there.
bool NbaLivePoseNear(const std::vector<uint32_t>& players, float x, float y, float z, float within,
                     NbaLivePose* out);

// That player's pose, by named player object.
bool NbaLivePoseOf(uint32_t player, NbaLivePose* out);

// Every skeleton the game posed in the last moment (the four players), joint by joint.
struct NbaLiveSkeleton {
  uint32_t skeleton = 0;
  int joints = 0;        // 59 or 61
  float s[61];           // uniform scale
  float q[61][4];        // world rotation x y z w
  float p[61][3];        // world position
};
int NbaLiveSkeletons(NbaLiveSkeleton* out, int max);
// The skeleton object of a named player object (what NbaLiveSkeleton::skeleton holds), 0 if unreadable.
uint32_t NbaLiveSkeletonOf(uint32_t player);

// The game's camera as it renders: View and Projection, row-vector (clip = [p 1] * view * proj).
bool NbaLiveCamera(float view[16], float proj[16]);

// A whole frame of the game's: every skeleton as the frame left it (all its passes in), and the
// camera then. NbaLiveSkeletons and NbaLiveCamera read whatever is there at the moment - some
// players a frame on from the others, the camera from either.
struct NbaLiveFrame {
  uint64_t id = 0;   // counts up, a frame at a time
  uint64_t ms = 0;   // NbaNowMs when it was complete
  bool cam_ok = false;
  float V[16] = {}, P[16] = {};
  int n = 0;
  NbaLiveSkeleton skels[8];
};
// The latest; false when there's none lately (not in a match, or the pose hook isn't there).
bool NbaLiveLatestFrame(NbaLiveFrame* out);
// A skeleton's newest finished pose, for a draw the game is making now: the frame being posed,
// once all its skeletons are; till then the last one's (any thread).
bool NbaLiveNewestPose(uint32_t skeleton, NbaLiveSkeleton* out);