# OpenJam TE

**NBA JAM: On Fire Edition on PC, remodded.** OpenJam TE (Tournament Edition) is a fork of
GTTeancum's [OpenJam](https://github.com/GTTeancum/OpenJam), the native PC port of the 2011 Xbox 360
game. Underneath it is OpenJam: same install, same mods, same game. On top it adds the extras below:
an in-game tweaks panel, more match options in the game's own menus, swapping players in the middle
of a match, and a companion editor for new teams, your own music and the classic 1993 arcade heads
and announcer.

> [!WARNING]
> **TE is buggy, and some of it can break the game. That's part of the fun.** It changes a running
> game it was never designed for: players can glitch, a match can crash, and some combinations of
> settings do strange things. Save often. If something goes badly wrong, use **Reset everything** on
> the F10 panel's Fun page, or delete `live_tweaks.ini` beside the game to start afresh.

You need your own copy of the game. Installing, mods, video settings, saves and Linux are all as in
OpenJam: see the **[OpenJam README](README_OPENJAM.md)**.

![In-game: Heat vs Mavericks](screenshots/ingame_heat_vs_mavs.png)

## What TE adds

### The F10 panel

Open it with **F10**, the **touchpad** (PlayStation pads), **Guide** (Xbox), or by **holding BACK**.
It is drawn in the game's own style and works with the pad: **LB / RB** change page, **A** chooses,
**B** goes back. Everything you set is saved in `live_tweaks.ini` beside the game and is still there
next time.

| Page | What's on it |
|---|---|
| **Camera** | The game's camera, a free camera you fly with the sticks, behind your player, first person from the player's eyes, and 12 set views (rims, overhead, sidelines, isometric, baselines). A dunk cam that cuts in for dunks, in 4 styles. Field of view, vibration, pause while in camera mode. First person and behind-the-player aren't perfect yet: expect odd angles and the camera passing through players. |
| **Body** | Body parts scaled per player or for everyone: feet, hands, forearms, arms, legs, neck, chest, the whole player. Head size per player or for everyone. |
| **Player** | The live player swap (below), and each player's ten ratings and height, live. |
| **Game** | Rim height (8-12 ft, from the next start), ball size, unlimited turbo per side, comeback assist (off, the game's, stronger) and the match's rules changed live, such as how many baskets in a row set a player on fire. |
| **Effects** | The game's fire effects whenever you like: flaming ball, players on fire, turbo and fire trails, bursts, burning nets, shattered glass. And extras it doesn't normally show in a match: power-up orbs, floor trails, chalk, the boss courts' light shows. |
| **Fun** | Next / previous music track, the classic or original announcer, animated head and ball sizes, the Big Head cheat's size, and Reset everything. |

### A Match tab in the game's Settings

The main options from the panel are also in the game's own **Options › Settings**, as a **MATCH** tab
next to **VIDEO**, from the main menu and from the pause menu during a match (**LT / RT** switch tabs):
camera, dunk camera, rim height, ball size, head size, unlimited turbo, comeback assist, baskets in a
row to catch fire, vibration. It and the panel share the same settings, so they always agree.

### Live player swap

Swap any player on court for any player in the game, mid-play. The face, skin, shoes, uniform,
jersey number and name on the back, HUD name and picture, ratings and height all change with them.

- **Hold RB + d-pad up / down**: the next / previous player for the chosen spot.
- **Hold RB + d-pad left / right**: choose which of the four players on court to change.
- The faces of the previous, current and next player show under the HUD's name bars while you pick.

The swap works from an index of the game's players that the
[OpenJam TE Editor](https://github.com/openjamte/OpenJam-TE-Editor) writes beside the game.

### Camera mode and pad shortcuts

| Press | Does |
|---|---|
| Tap **Share / BACK** | Camera mode: left stick moves, right stick turns, LT / RT down / up, R3 resets, Share or B returns to the game |
| **Share + R3** | Back to the game's own camera |
| **BACK + d-pad left / right** | Previous / next music track |
| **BACK + d-pad up / down**, **BACK + LB / RB** | The player swap, as with RB |

### Sound

- **Classic announcer**: with the arcade calls added by the editor, the panel switches between them
  and the game's own announcer at any time, mid-match included.
- **Music**: change track during play; your own song as the title music or in the soundtrack (editor).

## OpenJam TE Editor

The companion **[OpenJam TE Editor](https://github.com/openjamte/OpenJam-TE-Editor)** (Windows, one
exe) edits the game or any installed mod:

- players, teams, rules, saves and textures;
- **team packs**: export a whole team (players, looks, uniforms, team art) to a folder and import it
  into any game or mod; make a new team from a logo and two colours;
- **music**: your own songs as the title music or in the soundtrack;
- **classic arcade**: the 1993 game's pixel heads for 31 legends, and Tournament Edition's
  announcer ("He's on fire!"), made from your own MAME romsets (nothing of the arcade game is
  included);
- **patches**: share your changes as small `.jampatch` files.

## For developers

Building is as in OpenJam: see [BUILDING.md](BUILDING.md). TE's code is in `src/` (`live_tweaks`,
`camera`, `body_scale`, `game_tweaks`, `effects`, `player_swap`, `jersey`, `music`, `sound_packs`,
`match_settings`, `settings`), with notes at the top of each file. A number of `NBAJAM_*`
environment switches log what the game is doing, for research; each is described where it is read.

## Credits

All the port work (recompilation, kernel, graphics, the Mod Manager, PS3 mod support) is
**OpenJam**'s, by GTTeancum and GTRemyLebeau, built with
[ReXGlue](https://github.com/rexglue/rexglue-sdk). The mods are johnz1's and the PS3 modding
scene's.

Not affiliated with or endorsed by OpenJam's authors, EA, Midway, the NBA or Microsoft. No game
content is included.
