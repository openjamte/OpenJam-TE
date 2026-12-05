# OpenJam

> This is OpenJam's original README, put into bullets. The facts are OpenJam's.
> OpenJam TE installs, runs and takes mods the same way. For what TE adds, see the [OpenJam TE README](README.md).

> [!IMPORTANT]
> OpenJam will not receive any further updates. (OpenJam TE continues from its last release.)

- A native PC port of **NBA JAM: On Fire Edition** (Xbox 360, XBLA, 2011).
- Built with [ReXGlue](https://github.com/rexglue/rexglue-sdk).
- It is not an emulator:
  - The original PowerPC code is recompiled to C++ ahead of time.
  - That C++ is compiled for x86-64.
- **It runs and it plays.**

![In-game: Heat vs Mavericks](screenshots/ingame_heat_vs_mavs.png)

## Playing it

- **You need your own copy of the game.**
  - The game was sold on Xbox Live Arcade.
  - A purchased copy is a single signed container file on the console's drive.
  - Nothing here ships game content. Nothing here will get you a copy.
- **On Windows:**
  1. Download the release.
  2. Unzip it next to the container file.
  3. Run **NBA JAM Mod Manager.exe**.
     - It unpacks the game and sets up the folder.
     - After that, it is the only window you need: install a mod, choose which one loads, play.
- See [RELEASE.md](RELEASE.md) for what is in the download and what it does.

![The mod manager](screenshots/mod_manager.png)

### Mods

- **PS3 mods run here.**
  - The game's modding scene is on PS3. Mods are published as PlayStation 3 packages.
  - The manager opens a package and converts its artwork into the format this build reads.
  - Each mod gets its own game folder and its own save files.
- **Installed mods show on the game's main menu**, in the panel where JAMnet was:

![The mod list on the main menu](screenshots/menu_mod_list.png)

- **To load a mod from the menu:**
  - **Xbox pad:** hold **LT** and press **Y**. The orange box becomes a cursor. Press **A** to load.
  - **PlayStation pad:** **L2 + Triangle**, then the d-pad. **Cross** loads, **Circle** closes.
  - **Keyboard:** **F9** opens it. Arrow keys select, **Enter** loads, **Escape** closes.
  - The game restarts in that mod after about fifteen seconds.
- **Controllers in the chooser:**
  - It uses SDL on Windows and Linux, with native DualSense Edge support.
  - Any connected controller can open it. That pad keeps control until it closes.
  - Disconnecting that pad closes the chooser.
  - A reconnected controller works without a restart.

![Choosing a mod](screenshots/menu_mod_chooser.png)

johnz1's 1990s edition, in play:

![NBA JAM 1990s On Fire Edition](screenshots/mod_1990s_in_play.png)

### Video settings

- **Where:** Options › Settings › **Video** tab (beside Audio, Gameplay and Privileges).
- **Options:**
  - Windowed or fullscreen
  - Output resolution, up to 3840x2160
  - Render scale: the game drawn at two or three times its own resolution
    - At 16:9, 2x draws at 2560x1440 and 3x at 3840x2160.
    - Changing only the output size does not add internal detail.
  - Picture shape
  - Vsync
  - Refresh rate
- **When changes apply:**
  - Output resolution, render scale and refresh rate: the next start of the game.
  - All other options: at once.
- Settings are kept in `nbajam_ofe.toml` beside the game.
- **Refresh rate:**
  - **Original** (the default) keeps the existing timing.
  - **Match Display** uses the rate of the display the game opens on, if it is supported. If not, it keeps the original timing.
  - This is not an FPS unlock. It does not change your monitor's settings.
  - After you change displays, restart the game to use the new display's rate.
  - A `video_mode_refresh_rate` override in the settings file has priority.
- **Mouse:** the cursor is hidden in the game window. The game and its menus use controller input.
- **Renderers:**
  - Vulkan is the default on Windows and Linux.
  - Windows builds also have D3D12. To use it:
    - start with `--renderer=d3d12`, or
    - set `renderer = "d3d12"` in `nbajam_ofe.toml`.
  - ⚠️ D3D12 has a known device-removal failure when a match loads at higher render scales. Use Vulkan for those.
- **On Linux, use 2x render scale. 3x is experimental and can crash.**
  - Mesa llvmpipe (software Vulkan) cannot start at 3x: its buffer limit is below the 4.5 GiB that 3x needs.
  - The Linux 2x smoke test reached gameplay, but logged guest memory-exhaustion traps.
  - Linux 3x still needs a test on hardware Vulkan.
  - See the [v1.2 release notes](RELEASE_NOTES_v1.2.md) for the full results and limits.

### Saves and upgrades

- **Where saves are:** beside the executable.
  - `saves/base/`: the original game
  - `saves/<mod>/`: each mod
  - `cache/`: the shader cache
  - No `portable.txt` is needed. Command-line path overrides still work.
- **First start with no local progress (base game only):**
  - The game imports its old saves from the platform's old user-data folder.
    - On Windows: `Documents/nbajam_ofe`, also a redirected OneDrive Documents folder.
  - It copies save packages with their `Headers`, profile data and achievements.
  - It checks every copied file, then makes the local folder active.
  - The originals stay where they are.
  - Existing local progress is never overwritten or merged.
  - Base-game saves are never imported into a mod.
- **To upgrade to another game folder:** copy the whole `saves/` folder before you play.
- **To move saves from an older Windows install by hand:**
  1. Close the game.
  2. Back up both save locations.
  3. Copy the contents of `Documents/nbajam_ofe/` (but not `cache/`) into an empty `saves/base/` beside the new executable.
  4. Keep the player-ID folders and the `Headers` structure as they are.
  - Do not put base-game files in a mod's save folder.

### Download checksums and Tracy

- `TracyClientrd.dll` is the client of the [Tracy profiler](https://github.com/wolfpld/tracy), which ReXGlue uses.
- The DLL in OpenJam v1.1 is the same as the one in the official [ReXGlue v0.10.0 Windows SDK](https://github.com/rexglue/rexglue-sdk/releases/download/v0.10.0/rexglue-sdk-0.10.0-win-amd64.zip) (`win-amd64/bin/TracyClientrd.dll`).
- Its SHA-256:

```text
6e5afca2b13ee999fe21c33e049576d8de951b4d0e5054aafeb7c3a906227fe8
```

- **Antivirus:**
  - Kaspersky confirmed that its detection of this file was false. See [#15](https://github.com/GTTeancum/OpenJam/issues/15#issuecomment-6761159982).
  - If the detection stays, update your antivirus definitions.
- **Checksums in new releases:**
  - `SHA256SUMS.txt` lists every shipped file.
  - A `<release>.files.sha256` file is published next to the archive, so you can check the DLL without opening the archive.
  - Rebuilt DLLs can have different hashes. Use the list for your release.
- **To check a file:**
  - Windows: `Get-FileHash .\TracyClientrd.dll -Algorithm SHA256`
  - Linux: `sha256sum -c SHA256SUMS.txt` in the unpacked release folder

### Linux

- There is a native Linux download.
- **To play:**
  1. Unpack it.
  2. Put your container file beside `nbajam.sh`.
  3. Run `nbajam.sh`. The first time, it unpacks the game. Then it starts the game.
- **Mods:** install from a terminal with `./mods.sh install <file.pkg>`.
  - It uses the same code as the Mod Manager. It needs only Python 3.
- The readme in the download has the details.
- **Tested:** whole matches, mods included, on a software Vulkan driver in WSL.
- **Not tested yet:** a range of real graphics cards.
- Building it needs a patched SDK. See BUILDING.md.

### Steam Deck

- Both downloads work.
- **Windows release through Proton:**
  1. Add **NBA JAM Mod Manager.exe** to Steam as a non-Steam game.
  2. Properties › Compatibility: run it with Proton.
  3. Play from there.
  - Add `nbajam_ofe.exe` the same way to go straight into the game.
  - Under Proton it starts fullscreen. On a Steam Deck it uses 1280x800, so the picture fills the screen.
  - Tested: a whole match under Wine with vkd3d-proton and DXVK (what Proton uses).
- **Native Linux release:** add `nbajam.sh` to Steam the same way.
- Neither has been run on a real Deck yet.

## What this repository contains

- The port project only: configuration, hand-written source, and the tools made along the way.
- **No game content.** The build reads an extracted XBLA package. It never redistributes it.

| Path | What it is |
| --- | --- |
| `nbajam_ofe_manifest.toml` | Entry point for codegen |
| `nbajam_ofe_config.toml` | Hand-derived function boundaries |
| `nbajam_ofe_gaps.toml` | Functions recovered from gaps discovery missed |
| `src/` | Kernel stubs, diagnostics, instruction fixups, the mod chooser, the app class |
| `tools/` | Gap recovery, guest debugging, the post-codegen instruction repair, the mod pipeline and the manager |
| `templates/` | One codegen template override |
| `RELEASE.md` | What a release contains and what a player has to provide |

- `generated/` (≈166 MB, 5.7M lines) and `out/` can be made again. They are not tracked.
- See **[BUILDING.md](BUILDING.md)** for:
  - the toolchain and the build
  - how to run it
  - every local change and why it exists

## Status

- Boots to gameplay. Runs as the full version, not a trial.
- About 53,000 recompiled functions register. None are rejected.
- All 320 kernel imports resolve.
- Graphics, audio, input and the achievement store all start.
- The EA Sports intro video decodes correctly.
- PS3 mods run. All three published mods install from their original packages and play.
- **Known rough edges:**
  - The Xenos backend logs many "invalid" texture fetch constant warnings during play.
  - `memmap:\clips\` is not mapped.

## Notes

- The long-term target is an original Xbox port. The constraints there are mostly the opposite:
  - 64 MB unified memory, against the 360's 512 MB
  - one 733 MHz Pentium III, against three 3.2 GHz PowerPC cores
  - fixed-function-era shaders, against the Xenos
- This PC build is a correct reference to compare against.

---

- Not affiliated with or endorsed by EA, the NBA, or Microsoft.
- For preservation and educational purposes.
