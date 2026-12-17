// NBA JAM: On Fire Edition - world-space pose probe (diagnostic). See pose_probe.cpp.

#pragma once

#include <rex/ppc/context.h>

// Entry of sub_82653AC0 (blend two stored poses into a world-space skeleton).
void NbaPoseBlendEntry(PPCRegister& r3);
// 0x82653BAC: the blend's joint count (r29) is known; r30 = the object, f1 kept at r1+1660.
void NbaPoseBlend(PPCRegister& r1, PPCRegister& r29, PPCRegister& r30);
// 0x82654114: after either blend loop (both branch here).
void NbaPoseBlendDone(PPCRegister& r30);
