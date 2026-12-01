// NBA JAM: On Fire Edition - changing songs from the overlay and the pad. See music.cpp.

#pragma once

#include <rex/ppc/context.h>

// Ask for the next / previous song (done on the game thread by NbaMusicPump).
void NbaMusicNext();
void NbaMusicPrevious();

// The song playing now: the playlist (0 title, 1 menus, 2 in game), its position (1-based)
// and how many songs the list has. False before the music has started.
bool NbaMusicNowPlaying(int* playlist, int* number, int* count);

// From the pad hook, on a game thread: carry out what was asked for.
void NbaMusicPump(PPCRegister& r3);
void NbaFileReadSeen(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5, PPCRegister& r6);
