// NBA JAM: On Fire Edition - animation codec probe (diagnostic). See anim_probe.cpp.

#pragma once

#include <rex/ppc/context.h>

constexpr int kAnimProbeSites = 10;

void NbaAnimProbe(int site, PPCRegister& r3, PPCRegister& r4, PPCRegister& r5,
                  PPCRegister& r6, PPCRegister& r7);

#define NBA_ANIM_PROBE_DECL(addr)                                                    \
  void NbaAnimProbe_##addr(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5,         \
                           PPCRegister& r6, PPCRegister& r7);
NBA_ANIM_PROBE_DECL(828BE768)
NBA_ANIM_PROBE_DECL(828BEB48)
NBA_ANIM_PROBE_DECL(828BEDD0)
NBA_ANIM_PROBE_DECL(828BEF30)
NBA_ANIM_PROBE_DECL(828BF138)
NBA_ANIM_PROBE_DECL(828BF2A8)
NBA_ANIM_PROBE_DECL(828BF418)
NBA_ANIM_PROBE_DECL(828BF720)
NBA_ANIM_PROBE_DECL(828BF970)
NBA_ANIM_PROBE_DECL(828BF0A8)

// Hook at the entry of sub_828F78D8 (evaluate a clip at a frame): exports clips.
void NbaAnimExport(PPCRegister& r1, PPCRegister& r3, PPCRegister& r4, PPCRegister& r13);

// Hooks right after the game's own evaluate calls: record each (clip, frame) pose once.
void NbaAnimRecordA(PPCRegister& r3, PPCRegister& r31);
void NbaAnimRecordB(PPCRegister& r3, PPCRegister& r31);
void NbaAnimRecordC(PPCRegister& r3, PPCRegister& r31);
void NbaAnimRecordD(PPCRegister& r3, PPCRegister& r31);

// Hook at the entry of sub_82307BF0 (rig set-up stores a default value): NBAJAM_RIG_DUMP.
void NbaRigDefault(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5);
