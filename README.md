# OpenJam TE

**NBA JAM: On Fire Edition on PC, remodded.**

- OpenJam TE (Tournament Edition) is a fork of GTTeancum's [OpenJam](https://github.com/GTTeancum/OpenJam).
- OpenJam is the native PC port of the 2011 Xbox 360 game.
- Underneath, TE is OpenJam: the same install, the same mods, the same game.
- **In the game**, TE adds:
  - an in-game tweaks panel (F10): cameras, body sizes, rim height, ball size, fire effects and more
  - more match options in the game's own Settings menu
  - player swaps during a match
  - a new player look: our own player renderer, street and neon courts, show effects, and your own 3D characters
  - new cameras: behind the player, first person, dunk cam
- **The [OpenJam TE Editor](https://github.com/openjamte/OpenJam-TE-Editor)** (Windows, one exe) changes the game itself:
  - **Players:** looks, ratings, height, dunk packages, every roster field
  - **Teams:** names and colours; new teams from a logo and two colours
  - **Team packs:** export a whole team and import it into any game or mod
  - **Music:** your own song on the title screen; choose the soundtrack
  - **Animations:** any player doing any of the game's 587 animations in 3D; edit them in Blender and put them back in the game
  - **Characters:** bring in your own rigged models and send them to the game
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
>   - Select **Reset everything** on the F10 panel's MORE page, or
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
  - **MORE** page › **This panel**: text size, and **Panel back to its place**.

**The pages:** CAMERA · ARENA · BODY · PLAYER · GAME · EFFECTS · SOUND · MORE

- **CAMERA**
  - The game's camera
  - Free camera: fly it with the sticks
  - Behind your player
  - First person, from the player's eyes (or close behind the shoulder)
  - Set views: rims, overhead, sidelines, isometric, baselines
  - **Controls follow the camera**: from behind the player, up is forward
  - **Dunk cam**: cuts in when the game plays a dunk (alley-oops too). Styles: circling, from the rim (still, wide, straight down the court), the dunker's eyes and more
  - Field of view; pause the game while in camera mode
  - ⚠️ First person and behind-the-player are not perfect yet. Expect odd angles and the camera passing through players.
- **ARENA**: the new player look (see below)
  - **New player look**: our own renderer draws the players, posed from the game's skeletons
  - **Court**: the game's arena, a street court, or a neon synthwave grid; no crowd; court lines
  - **Light**: colour, rim lights
- **BODY**
  - Scale body parts for one player or for all players: feet, hands, forearms, arms, legs, neck, chest, the whole player
  - Head size, head animation, the Big Head cheat's size
- **PLAYER**
  - **Swap players**: the live player swap (see below)
  - **Characters**: your own rigged models, for everyone or per player (see below)
  - **Stats**: each player's ten ratings and height, live
- **GAME**
  - Rim height, 8-12 ft (from the next start of the game)
  - Ball size
  - Unlimited turbo, per side
  - Comeback assist: off, the game's own, or stronger
  - Live rule changes, for example how many baskets in a row set a player on fire
  - **Who plays**: the computer plays your players too: sit back and watch
  - **Controller**: vibration
- **EFFECTS**
  - The game's fire effects, at any time: flaming ball, players on fire, turbo and fire trails, bursts, burning nets, shattered glass
  - Extra effects that a match does not usually show: power-up orbs, floor trails, chalk, the boss courts' light shows
  - One-shot effects on the ball or a player: shatter, fire ring, splash, teleport, meteor
    - Tick them, then they go off by themselves (every second by default), or press **Go**.
  - **Show effects** (with the new player look): lasers, smoke, particles, afterimages, dust at landings, an on-fire burning look, player shadows. Each has its own opacity.
- **SOUND**
  - Classic or original announcer
  - Next / previous music track
- **MORE**
  - Start the demo
  - **This panel**: text size, and **Panel back to its place**
  - **Reset everything**

### The new player look

- **F10 › ARENA › New player look** turns on our own renderer for the players.
  - The game still plays the match. Every frame, our renderer reads the game's skeletons and draws the players itself.
  - Each player's own kit, name and number, read from the game.
- **Courts:** the game's arena, a street court (asphalt, a wire fence, chain nets, a rooftop), or a neon synthwave grid with a horizon sun. Skies to go with them; the grid can scroll and be raised or lowered.
- **Show effects** (F10 › EFFECTS): lasers, smoke, particles, afterimages, and more.
- **Characters** (F10 › PLAYER › Characters): any rigged character you bring in with the [editor](https://github.com/openjamte/OpenJam-TE-Editor) (Animations tab › Bring in a model..., then Send to the game).
  - One character for everyone, or one per player.
  - They keep their own body shape; the game's animations drive them, and their hands still reach the ball.
  - **Size**, and **Realistic shading**: skin, shine and surface detail from the model's own maps, lit by the arena.
- ⚠️ Experimental. Some views and combinations still look odd.

| | |
|---|---|
| ![Characters: Rocketbox athletes playing the game's animations](screenshots/te_characters.jpg) | ![Robots, an alien and space marines at 1.6x size](screenshots/te_characters_robots.jpg) |
| ![Neon grid court with lasers](screenshots/te_neon_lasers.jpg) | ![Street court](screenshots/te_street_court.jpg) |
| ![Dunk cam from the rim](screenshots/te_dunk_cam_rim.jpg) | ![On fire: the burning look](screenshots/te_on_fire.jpg) |
| ![The new player look: each player's kit, name and number](screenshots/te_new_player_look.jpg) | |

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
- **F8** starts and stops it (or **Start the demo** on the F10 panel's MORE page).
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
