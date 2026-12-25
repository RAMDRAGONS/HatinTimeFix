# HatinTimeFix

A mod for the 64-bit PC version of A Hat in Time that fixes technical problems in the game, with a few graphics tweaks alongside.

Fixes:
- Slow startup and high memory use with large Steam Workshop collections
- Cropped picture and oversized HUD on ultrawide screens
- Keyboard prompts for controllers until you press a key, and Xbox 360 button prompts on every XInput controller
- Grass and distant stand-in pictures that ignore the draw distance setting
- Uneven frame times caused by reflection probes in mod maps

Tweaks:
- Replacements for the game's ambient occlusion and Complex depth of field
- The game's screen-space reflections in every level, faster, and optionally on every shiny material
- Optional bounce light and longer draw distance

You don't need any Workshop mods to use it. It is a single `dinput8.dll` placed next to the game's executable, plus a settings file. It adds one controller file to the game and does not change any existing game or mod files.

> [!IMPORTANT]
> There are no prebuilt downloads yet. To use it you build the DLL yourself (see [Building](#building)).

- [Requirements](#requirements)
- [How to install](#how-to-install)
- [What it does](#what-it-does)
- [Settings](#settings)
- [Known issues](#known-issues)
- [FAQ](#faq)
- [Building](#building)
- [Credits](#credits)
- [License](#license)

## Requirements

- A Hat in Time on Steam, run with the 64-bit `HatinTimeGame.exe` in `Binaries/Win64`.
- Windows, or Linux with Proton.
- No Workshop mods are needed. The loading and memory fixes help most with hundreds of mods installed and have little to do with only a few. The rest doesn't depend on how many you have.

The mod finds the game code it changes by searching for it when the game starts. If a game update moves or changes that code, the affected fixes switch themselves off and say so in the log, and the rest keep working.

## How to install

1. Build `dinput8.dll` (see [Building](#building)), or get it from someone who did.
2. Open the game folder: in Steam, right-click A Hat in Time, then **Manage > Browse local files**.
3. Copy `dinput8.dll` and `HatinTimeFix.ini` into `Binaries/Win64`, next to `HatinTimeGame.exe`.
4. **Linux/Proton only** (Windows users skip this): in the game's Steam properties, set the launch options to `WINEDLLOVERRIDES="dinput8=n,b" %command%`.
5. Optional, for button prompts of a Switch 2 Pro Controller: copy `mod/Gamepads/SwitchPro2_XInput.ini` into `HatinTimeGame/Config/Gamepads`.
6. Start the game. A `HatinTimeFix.log` file appears next to `HatinTimeGame.exe`; its first line starting with `HatinTimeFix:` means the mod loaded.

To uninstall, delete `dinput8.dll` from `Binaries/Win64`, and `SwitchPro2_XInput.ini` from `HatinTimeGame/Config/Gamepads` if you copied it.

### Optional: replacement memory allocator

The build can also produce a `tbbmalloc.dll` that serves the game's memory allocations from [mimalloc](https://github.com/microsoft/mimalloc). It lowers memory use further and speeds up per-map mod setup.

1. Back up the game's own `Binaries/Win64/tbbmalloc.dll`.
2. Copy the built `tbbmalloc.dll` over it.

Verifying the game files in Steam, or reinstalling the Modding Tools, puts the original back. To undo it yourself, restore your backup.

## What it does

Everything here is on by default unless it says otherwise. Almost all of it can be switched off piece by piece in `HatinTimeFix.ini`.

### Fixes

**Startup and loading** (mostly noticeable with many mods installed)
- Reads and decompresses mod packages in parallel on all CPU cores instead of one IO thread.
- Removes repeated work the game does once per installed mod: Steam queries, mod list copies, probes for missing localization files.
- Larger object lookup tables, so finding objects by name stays fast with many mods loaded.
- Loading screens no longer slow down the load by drawing frames as fast as possible.
- Skips the "Ambiguous package name" popup that holds up startup when two mods ship a package with the same name (the game keeps the first package either way).

**Memory and video memory** (mostly noticeable with many mods installed)
- Mod textures stream their high-resolution levels in when needed instead of all staying in video memory, sized to your GPU automatically.
- Mod music and sound data stays on disk until a sound first plays.
- Byte-identical textures shipped by different mods share one copy in video memory.
- Drops editor-only source images that mod textures carry but the game never uses.

On one test setup with about 840 installed mods, texture streaming and sounds on demand together lowered peak memory during startup from 20.4 GB to 15.4 GB and mod texture video memory from about 6.5 GB to about 2.5 GB. Results depend on your mods and hardware.

**Frame times**
- Reflection probes in mod maps spread their work over several frames, which removes the alternating long and short frames they caused.
- Faster UnrealScript class lookups and array sorting, which mod menus and the Death Wish map lean on.

**Draw distance**
- Grass and the flat pictures that stand in for far Pons, torches and hookshot points now follow the game's draw distance setting. The pictures used to overlap with the real ones or leave a gap.

**Menus**
- Things that a menu cuts off at the edge of a window, such as the items in a shop with many of them, no longer show outside it. The game got this wrong depending on what was in view behind the menu, and always in split screen.

**Camera close-ups**
- The shop and the decoration stand no longer blur the character or decoration their camera looks at.
- Textures load in the detail that a zoomed in camera needs, so the Badge Seller's face is no longer blurry in his shop.

**Ultrawide screens**
- On screens wider than 16:9, keeps the full height of the picture and widens the sides instead of cropping the top and bottom, in gameplay and cutscenes. Dialogue boxes, subtitles, the corner HUD and the homing attack and hookshot prompts keep their 16:9 size, and the act select screen, the inventory's item picker and the mod level menu line up again. Other menus and full-screen effects are not adjusted yet.

**Controllers**
- Button prompts match the controller from the start. The game showed keyboard prompts until you pressed a key and went back to the controller.
- XInput controllers can use their own button prompts and binds instead of always the Xbox 360 ones. A file for the Switch 2 Pro Controller under Proton is included, with A to jump and confirm, B to interact and cancel, X to attack and Y to look up. Change its `[Binds]` section to rebind.
- The Switch button prompts shown in the world cover every button the game has artwork for, whichever one Interact and Attack are on: red for Interact, blue for Attack.

### Tweaks

These change how the game looks, by choice rather than to fix something.

- Replaces the game's ambient occlusion with a more accurate version without grain or dark outlines. It is also faster at the High setting. Some levels turn it off, so there is also an option, off by default, to force it on in every level.
- Replaces the game's Complex depth of field with one that costs about the same however large the blur is. Things in front also blur over what is behind them.
- Extends the game's screen-space reflections, which mirror what is on screen. They work in every level instead of only in those that turn them on, and cost less, because no work is done where nothing is reflective. There is also an option, off by default, to show them on every shiny material, mods included, instead of only on those made for them. This needs a build of the game with a Reflection Quality setting (the experimental branch, since December 25, 2026).
- Optional bounce light, off by default: colors spread from lit surfaces to what is next to them, so a red wall tints the floor in front of it.
- Optional longer draw distance, off by default: multiplies the game's setting beyond what the menu offers.

## Settings

Everything is configured in `HatinTimeFix.ini` next to `HatinTimeGame.exe`. Each setting has a comment above it explaining what it changes; `1` turns a fix on and `0` turns it off. `[General] Enabled=0` turns the whole mod off without uninstalling it.

Settings people most often change:

| Setting | What it does |
|---|---|
| `[Reflections] AllLevels` | On by default. Allows the game's screen-space reflections in every level. `0` leaves them to levels that turn them on, which the game's own levels do not. Can be changed while the game runs. |
| `[Reflections] AllMaterials` | Off by default. Shows them on every shiny material, mods included, instead of only on materials made for them. Can be changed while the game runs. |
| `[Reflections] CurrentSurfaces` | On by default, only used with `AllMaterials`. Draws shiny surfaces one more time each frame so their reflections do not lag a frame behind. `0` saves that work. Can be changed while the game runs. |
| `[Reflections] CurrentColors` | On by default. Keeps reflections from getting outlines or flickering while the camera turns. Can be changed while the game runs. |
| `[Reflections] Smooth`, `PassBehind`, `SharpContacts` | On by default. Smooth out the grain of reflections on rough surfaces, close the gaps that thin objects leave in them, and keep surfaces from reflecting their own glow where they touch other things. Can be changed while the game runs. |
| `[Reflections] VarySteps` | Off by default. Turns the coarse stairs at the edges of reflections into fine grain. Can be changed while the game runs. |
| `[Reflections] Steps`, `Rays`, `Height` | Adjust quality and cost beyond the game's setting. `0` (default) uses the game's. Can be changed while the game runs. |
| `[AmbientOcclusion] Method` | `0` the game's own, `1` XeGTAO (default), `2` GT-VBAO, which handles fences and other thin things better at about 1.3 times the cost. Can be changed while the game runs. |
| `[AmbientOcclusion] AllLevels` | Off by default. Turns ambient occlusion on in levels that disable it. |
| `[BounceLight] Enabled` | Off by default. Adds light that surfaces pass on to each other, which changes the look of the game. Needs the game's Ambient Occlusion setting to be on. Can be changed while the game runs. |
| `[DepthOfField] Enabled` | On by default. Replaces the blur of the game's Complex depth of field setting. Can be changed while the game runs. |
| `[DepthOfField] Size` | `1` by default. Size of the blur compared to the game's, for Standard and Complex. Can be changed while the game runs. |
| `[DrawDistance] Scale` | `1` by default. Multiplies the game's Draw Distance setting: `2` keeps things visible twice as far away. Costs processor time. Can be changed while the game runs. |
| `[Ultrawide] WidenView` | On by default. Shows more at the sides on screens wider than 16:9 instead of cropping the top and bottom. |
| `[Input] PromptsFromStart` | On by default. Shows controller prompts as soon as a controller is connected. |
| `[Input] MatchXInputPads` | On by default. Lets XInput controllers use their own prompts and binds. |
| `[ModList] SkipDisabledMods` | Off by default. When on, mods switched off in the mod menu are not loaded at all. Re-enabling one then needs a restart. |
| `[Textures] StreamPoolSizeMB` | Video memory budget for texture streaming. `0` picks half of your GPU's memory, up to 8 GB. |
| `[Textures] StreamTextureGroups` | Which kinds of mod textures stream. |
| `[Profile] CaptureKey` | A key that records a performance profile into the log. `0` (default) turns it off. |

The `[Profile]` and `[Census]` sections are diagnostics for finding slow spots. They write detailed timings to the log and some of them slow the game down, so leave them off unless you are investigating a problem.

## Known issues

- **Mod textures look blurry for a moment** when they first come into view, while their sharper versions load. Turn off `[Textures] StreamModTextures` if this bothers you, at the cost of more video memory.
- **A short hitch the first time a mod's music track plays**, while it is read from disk. Turn off `[Sounds] LoadModSoundsOnDemand` to load all mod sound at startup as before.
- **Reflections only show what is on screen.** They fade to the game's fixed reflections near the screen edges and for anything hidden from view. Lower the game's Reflection Quality setting, or turn it off, if they cost too much performance.
- **Ambient occlusion is less clean with MSAA anti-aliasing**, because the depth buffer cannot be read directly then. FXAA does not have this problem.
- **After a game update** some fixes may switch themselves off. `HatinTimeFix.log` lists what could not be found.

## FAQ

**How do I know it's working?**
Open `HatinTimeFix.log` in `Binaries/Win64`. It records each step of startup with timings, and notes any fix that turned itself off.

**The game crashed. What do I send?**
`HatinTimeFix.log` from `Binaries/Win64`; crash details are written to the end of it. Try `[General] Enabled=0` to check whether the crash happens without the mod.

**Does it work with ReShade or other DLL mods?**
Yes, as long as no other mod also installs as `dinput8.dll`.

## Building

The DLL is cross-compiled from Linux with mingw-w64.

You need `x86_64-w64-mingw32-gcc`/`g++` (mingw-w64), CMake 3.20 or newer, and git.

1. Clone with submodules:
   ```sh
   git clone --recursive https://github.com/RAMDRAGONS/HatinTimeFix.git
   cd HatinTimeFix
   ```
   For an existing clone, run `git submodule update --init`.
2. Configure:
   ```sh
   cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-x86_64.cmake -DCMAKE_BUILD_TYPE=Release
   ```
3. Build:
   ```sh
   cmake --build build
   ```
   This produces `build/dinput8.dll` and, from the mimalloc submodule, `build/tbbmalloc.dll`.
4. Install into the game folder (replace the path with yours):
   ```sh
   cmake --install build --prefix "/path/to/steamapps/common/HatinTime/Binaries/Win64"
   ```
   This copies `dinput8.dll` and `HatinTimeFix.ini`, and `SwitchPro2_XInput.ini` into `HatinTimeGame/Config/Gamepads`. Add `--component allocator` to install the replacement `tbbmalloc.dll` instead; back up the original first.

`tools/check_sigs.py` checks that the code patterns in `src/game.cpp` still match a given game executable, which helps after a game update:

```sh
python3 tools/check_sigs.py src/game.cpp "/path/to/HatinTime/Binaries/Win64/HatinTimeGame.exe"
```

Each pattern should report `1 match`.

## Credits

- [XeGTAO](https://github.com/GameTechDev/XeGTAO) by Intel, which the ambient occlusion is ported from (MIT license).
- [MinHook](https://github.com/TsudaKageyu/minhook) by Tsuda Kageyu, for function hooking (BSD 2-clause license).
- [mimalloc](https://github.com/microsoft/mimalloc) by Microsoft, for the optional allocator (MIT license).

## License

HatinTimeFix is licensed under the GNU General Public License v3.0. See [LICENSE](LICENSE). MinHook, mimalloc and XeGTAO keep their own licenses, found in their folders under `third_party/`.
