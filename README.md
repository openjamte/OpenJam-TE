# OpenJam TE

**NBA JAM: On Fire Edition on PC, remodded.**

- OpenJam TE (Tournament Edition) is a fork of GTTeancum's [OpenJam](https://github.com/GTTeancum/OpenJam).
- OpenJam is the native PC port of the 2011 Xbox 360 game.
- Underneath, TE is OpenJam: the same install, the same mods, the same game.
- **In the game**, TE adds:
  - an in-game tweaks panel (F10): cameras, body sizes, rim height, ball size, fire effects and more
  - more match options in the game's own Settings menu
  - player swaps during a match
- **The [OpenJam TE Editor](https://github.com/openjamte/OpenJam-TE-Editor)** (Windows, one exe) changes the game itself:
  - **Players:** looks, ratings, height, dunk packages, every roster field
  - **Teams:** names and colours; new teams from a logo and two colours
  - **Team packs:** export a whole team and import it into any game or mod
  - **Music:** your own song on the title screen; choose the soundtrack
  - **Animations:** any player doing any of the game's 587 animations in 3D; edit them in Blender and put them back in the game
  - **Classic arcade:** the 1993 pixel heads for 31 legends, and Tournament Edition's announcer
  - **Rules and gameplay:** match rules, speed, dunk range, shot chance, and 382,000 more values
  - **Saves:** unlock all players, teams and Jam Store items
  - **Patches:** share your changes as small `.jampatch` files

> [!WARNING]
> **TE is buggy, and some of it can break the game. That is part of the fun.**
> - TE changes a running game that was not designed for it.
> - Players can glitch. A match can crash. Some combinations of settings do strange things.
> - Save often.
> - If something goes badly wrong:
>   - Select **Reset everything** on the F10 panel's Fun page, or
>   - Delete `live_tweaks.ini` beside the game.

## Before you start

- You need your own copy of the game.
- Install TE the same way as OpenJam. See the **[OpenJam README](README_OPENJAM.md)** for:
  - installing and unpacking the game
  - mods
  - video settings
  - saves
  - Linux and Steam Deck

![In-game: Heat vs Mavericks](screenshots/ingame_heat_vs_mavs.png)

## What TE adds

### The F10 panel

- **To open or close it**, do one of these:
  - Press **F10**.
  - Click the **touchpad** (PlayStation pads).
  - Press **Guide** (Xbox pads).
  - Hold **BACK**.
- **To use it with a pad:**
  - **LB / RB**: change page
  - **A**: choose
  - **B**: go back
- **Your settings stay.** The panel saves them in `live_tweaks.ini` beside the game.
- **With the mouse:** drag the panel to move it. Drag its edges or corner to resize it.
  - **Fun** page › **This panel**: text size, and **Panel back to its place**.

**The pages:**

- **Camera**
  - The game's camera
  - Free camera: fly it with the sticks
  - Behind your player
  - First person, from the player's eyes (or close behind the shoulder)
  - 12 set views: rims, overhead, sidelines, isometric, baselines
  - Dunk cam: cuts in for dunks, 4 styles
  - The heads turn with our camera: from behind a player you see the back of the head, from the side the side
    - The head stays on the neck from any angle. If a head sheet's back drawing is off, nudge it with **Back of the head on the neck** (Camera page)
  - Field of view, vibration, pause while in camera mode
  - ⚠️ First person and behind-the-player are not perfect yet. Expect odd angles and the camera passing through players.
- **Body**
  - Scale body parts for one player or for all players: feet, hands, forearms, arms, legs, neck, chest, the whole player
  - Head size for one player or for all players
- **Player**
  - The live player swap (see below)
  - Each player's ten ratings and height, live
- **Game**
  - Rim height, 8-12 ft (from the next start of the game)
  - Ball size
  - Unlimited turbo, per side
  - Comeback assist: off, the game's own, or stronger
  - Live rule changes, for example how many baskets in a row set a player on fire
- **Effects**
  - The game's fire effects, at any time: flaming ball, players on fire, turbo and fire trails, bursts, burning nets, shattered glass
  - Extra effects that a match does not usually show: power-up orbs, floor trails, chalk, the boss courts' light shows
  - One-shot effects on the ball or a player: shatter, fire ring, splash, teleport, meteor
    - Tick them, then they go off by themselves (every second by default), or press **Go**.
- **Fun**
  - Next / previous music track
  - Classic or original announcer
  - Animated head, ball and body sizes
  - **The computer plays your players too**: sit back and watch
  - The Big Head cheat's size
  - **Reset everything**

### MATCH tab in the game's own menus

- **Where:**
  - **Before a match:** the **PRIVILEGES** screen after you choose the teams, next to **GAMEPLAY** and **PRIVILEGES**.
  - **Options › Settings › MATCH**, next to **VIDEO**, from the main menu.
  - **The pause menu:** Options › Settings › MATCH.
- **LT / RT** change tab.
- **Options:**
  - **Match:** camera, dunk camera, rim height, ball size, head size, unlimited turbo, comeback assist, baskets in a row to catch fire, vibration
  - **Bodies, for everyone:** player size, big feet, hands, arms, legs, Big Head cheat size
  - **Effects:** ball look, shoe fire, floor trails, boss light show, how often ticked one-shot effects go off
- The MATCH tab and the F10 panel use the same settings. A change in one shows in the other.
- The F10 panel still has the finer controls: per-player sizes and effects, sliders, and the **Go** buttons.

### Live player swap

- Swap a player on court for any player in the game, during play.
- These change with the player:
  - face, skin, shoes, uniform
  - jersey number and the name on the back
  - HUD name and picture
  - ratings and height
- **Controls:**
  - **Hold RB + d-pad left / right**: choose which of the four players to change.
  - **Hold RB + d-pad up / down**: the next / previous player for that spot.
- While you choose, the previous, current and next faces show under the HUD's name bars.
- The swap needs an index of the game's players. The [OpenJam TE Editor](https://github.com/openjamte/OpenJam-TE-Editor) writes it beside the game.

### Camera mode and pad shortcuts

- **Tap Share / BACK**: camera mode.
  - Left stick: move
  - Right stick: turn
  - LT / RT: down / up
  - R3: reset
  - Share or B: back to the game
- **Share + R3**: the game's own camera again.
- **BACK + d-pad left / right**: previous / next music track.
- **BACK + d-pad up / down** and **BACK + LB / RB**: the player swap (same as RB).

### Demo mode

- Every feature in turn, with a caption for each: made for showing TE off in a video.
- **F8** starts and stops it (or **Start the demo** on the F10 panel's Fun page).
  - Start it before a match. Then start a match: the demo begins when the match does.
- It runs about 4½ minutes. When it ends, or you press F8, your own settings come back.
- The computer plays all four players. Each caption says where the setting is on the F10 panel, and the panel opens on that page.
- **Change it:** `demo_script.txt` beside the game (written the first time the demo runs) has its order, timings and captions.
- **Record it:** set `NBAJAM_AUDIO_RECORD=<file>` and the game writes its sound to that file. Record the window at the same time, and `tools/cut_demo.py` makes the full video, a clip per caption, and YouTube chapters.

### Sound

- **Classic announcer**
  - Add the arcade calls with the editor.
  - Then switch between them and the game's own announcer at any time, also during a match.
- **Music**
  - Change track during play.
  - Use the editor to put your own song in as the title music or in the soundtrack.

## OpenJam TE Editor

- **[OpenJam TE Editor](https://github.com/openjamte/OpenJam-TE-Editor)**: Windows, one exe.
- It edits the base game or any installed mod:
  - players, teams, rules, saves and textures
  - **team packs**: export a whole team (players, looks, uniforms, team art) and import it into any game or mod
  - **new teams** from a logo and two colours
  - **music**: your own songs as the title music or in the soundtrack
  - **classic arcade**: the 1993 game's pixel heads for 31 legends, and Tournament Edition's announcer ("He's on fire!")
    - Made from your own MAME romsets. Nothing from the arcade game is included.
  - **animations**: view them in 3D, open them in Blender, and put edited ones back in the game (TE plays `anim_replace.bin` beside the exe)
  - **new mods**: a copy of the base game to change, in seconds
  - **patches**: share your changes as small `.jampatch` files

## For developers

- Build TE the same way as OpenJam. See [BUILDING.md](BUILDING.md).
- TE's code is in `src/`:
  - `live_tweaks`, `camera`, `body_scale`, `game_tweaks`, `effects`
  - `player_swap`, `jersey`, `music`, `sound_packs`
  - `match_settings`, `settings`
- Each file starts with notes on how it works.
- `NBAJAM_*` environment switches log what the game does, for research. Each switch is described where the code reads it.

## Credits

- **OpenJam**, by GTTeancum and GTRemyLebeau: all the port work (recompilation, kernel, graphics, the Mod Manager, PS3 mod support).
- **[ReXGlue](https://github.com/rexglue/rexglue-sdk)**: the recompiler OpenJam is built with.
- **johnz1** and the PS3 modding scene: the mods.

---

- Not affiliated with or endorsed by OpenJam's authors, EA, Midway, the NBA or Microsoft.
- No game content is included.
