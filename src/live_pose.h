// NBA JAM: On Fire Edition - the players' live world-space skeletons. See live_pose.cpp.

#pragma once

#include <cstdint>
#include <vector>

// From the pose hook (src/pose_probe.cpp, every frame): a skeleton object and its joint count.
void NbaLivePoseSeen(uint32_t skeleton, uint32_t joints);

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
