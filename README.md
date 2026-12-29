<p align="center">
  <img src="artwork/barrel-roll-stars.png" width="144" alt="BRPS64 barrel-roll icon">
</p>

<h1 align="center">BarrelRollPS64 (BRPS64)</h1>

<p align="center"><strong>V1.1.0</strong> · A PS5 recompiler for the Nintendo Switch 2 version of <em>Star Fox</em>.</p>

BRPS64 brings SpaceAnimalsRecomp to PlayStation 5. After the first language selection, BRPS64 automatically detects the game and update in the app folder. The PS5 verifies the backup, translates the game code for its CPU, and compiles the graphics shaders for its GPU. It saves the finished build on the console. On later launches, the **BRPS64** Home tile starts the game.

<p align="center">
  <a href="https://github.com/geeohgeesus/BRPS64/releases/latest"><strong>Downloads</strong></a> ·
  <a href="#install-and-play">Install and play</a> ·
  <a href="#controls">Controls</a> ·
  <a href="#debug-menu">Debug menu</a> ·
  <a href="#performance-and-known-issues">Performance</a> ·
  <a href="#campaign-co-op-on-one-ps5">Local co-op</a> ·
  <a href="https://github.com/geeohgeesus/BRPS64/issues/new?template=bug_report.yml">Report a bug</a> ·
  <a href="#credits-and-license">Credits</a>
</p>

## What's new in 1.1.0

- **Local campaign co-op** lets two players share one ship on one PS5. [Swap pilot and gunner roles](#campaign-co-op-on-one-ps5) by tilting both controllers or pressing **L3 + R3**.
- **16 language options** include regional variants. Choose one at first launch or follow the PS5 system language.
- **Gameplay fixes** address slow motion during heavy collisions, including the boulder sequence on Macbeth. The base PS5 averaged **59.8 FPS** during the [Macbeth gameplay test](#performance-and-known-issues).
- **Automatic setup** finds the game and update by their contents. Setup saves progress during long CPU builds and reuses verified work after an interruption.

**Online is not yet working.** The option remains visible in the play mode menu. Selecting it does nothing.

[Full 1.1.0 release notes](https://github.com/geeohgeesus/BRPS64/releases/tag/v1.1.0)

## What you need

| Requirement | Details |
| --- | --- |
| Console | A PS5 that supports folder-based homebrew. The base PS5 used for testing ran firmware **13.60**. |
| Required launcher | **ShadowMount** registers the BRPS64 Home tile and mounts the app folder so it can run. [ShadowMountPlus](https://github.com/drakmor/ShadowMountPlus) |
| Player download | Open the [latest release](https://github.com/geeohgeesus/BRPS64/releases/latest) and get `PPSA96464.zip` from **Assets**. The checksum is in `SHA256SUMS.txt`. |
| PS5 Home tile | **BRPS64** · title ID `PPSA96464` |
| Your game backup | A decrypted `.nup` of *Star Fox* with update **[1.2.0](https://en-americas-support.nintendo.com/app/answers/detail/p/1095/c/950/a_id/71644)** (`v131072`), game title ID `0400E88025B1A000` |
| Tested display | 1920 × 1080 with a 60 fps target |

The download contains the BRPS64 player and build tools. The game code, textures, shaders, and music come from the player’s backup.

## Install and play

**Version note.** Some BRPS64 builds display **2.0.0** during setup. That label refers to *Star Fox* **1.2.0** (`v131072`). If your backup already includes this update, you can keep using it.

**Updating from 1.0.0?** Close BRPS64 and merge the new `PPSA96464` folder into the existing one. Leave your game files and saves in place. Choose a language at the first prompt and let BRPS64 finish updating the saved build.

1. Make sure **ShadowMount is installed and running** on your PS5. BRPS64 requires it for this folder install and for launching the game from Home.
2. Extract **`PPSA96464.zip`**. It contains a `PPSA96464` folder with `eboot.bin` at its root. The release includes `SHA256SUMS.txt` to verify the download.
3. Put your game and update **1.2.0** beside `eboot.bin` in `/data/homebrew/PPSA96464/`. A combined `.nup` or separate game and update NUPs work. Filenames can stay as they are.
4. Launch **BRPS64**. Choose a language if prompted. The player scans the folder, verifies the files and builds automatically. Once the build finishes, the game starts.

A backup named `Star Fox.nup` would sit beside `eboot.bin` as shown below.

```text
/data/homebrew/PPSA96464/
├── eboot.bin
└── Star Fox.nup
```

BRPS64 creates its working folders on first launch. When the backup contains an uncompressed game archive, the player verifies its SHA-256 and reads the assets in place. Keep the files at the same paths for future launches. Setup extracts compressed game archives to the console.

<details>
<summary>Resuming setup or updating the player</summary>

Hold **Circle** for two seconds to cancel setup. Press **X** to retry or relaunch BRPS64. Setup verifies saved work and resumes interrupted raw copies. CPU modules built with checkpoints can also resume partway through. Missing or damaged objects are rebuilt. After a successful build, opening the tile loads the prepared game.

The player lives in `/data/homebrew/PPSA96464/`. The default build data and settings live in `/data/BRPS64/`, and campaign saves live in `/data/BRPS64/save/`. To update, close BRPS64 and copy the contents of the new player ZIP’s `PPSA96464` folder over the existing files. Leave your `.nup` in place.

On first launch after an update, BRPS64 renames the old `/data/sar-ps5/` folder to `/data/BRPS64/`. The save, settings, logs and existing build move together. No manual transfer is needed. If both folders already contain data, BRPS64 leaves both intact and prefers the folder with the campaign save. When both contain saves, `/data/BRPS64/` takes priority.

</details>

## Controls

| Where | DualSense | Action |
| --- | --- | --- |
| First launch | D-pad, then X | Choose and save a game language |
| Setup | Hold Circle for 2 seconds | Cancel the current build |
| Setup stopped | X | Rescan and retry |
| In a mission | Options, then click the touchpad | Open the [debug menu](#debug-menu) |

### Game language

Version 1.1.0 adds a language picker. It appears the first time you launch the game after a fresh install or an update from 1.0.0. Use the **D-pad** to choose **Follow PS5** or a specific language, then press **X** to save. To change it later, open **Settings → Gameplay → Language (next launch)** and restart BRPS64.

Available choices are Japanese, English (US or UK), French (France or Canada), German, Italian, Spanish (Spain or Latin America), Dutch, Portuguese (Portugal or Brazil), Russian, Korean, and Chinese (Simplified or Traditional).

### Campaign co-op on one PS5

Version 1.1.0 adds two-controller campaign co-op. Both players share one ship and one screen.

1. Sign each DualSense into a different local PS5 user.
2. Start BRPS64 with the first controller. Choose **Campaign → Co-op: Local**.
3. Press **X** on the controls page. BRPS64 pairs the controllers automatically.

| Role | Starting controller | Controls |
| --- | --- | --- |
| Pilot | P1 | Hold the controller flat with the buttons facing up. Steer with the left stick. |
| Gunner | P2 | Hold the controller upright with the buttons facing you. Aim with the right stick and fire with R2. |

#### Swap roles during a mission

- **Tilt together.** The pilot tips their controller upright so the buttons face them. At the same time, the gunner lowers theirs flat so the buttons face up. Hold for about a third of a second. The player holding the flat controller now pilots. Holding both controllers the same way keeps the current roles.
- **Use the sticks.** Either player can click both sticks (**L3 + R3**) at the same time on their own controller. Release both before pressing again to swap back.

## Debug menu

During a mission, press **Options** to pause, then **click the touchpad** when the **Debug** prompt appears. Move up or down to highlight a row and left or right to change its value. To resume, press **Circle** to back out to the pause screen and select **Continue**.

### Mission cheats

Open **Arwing Settings** for the following controls.

- **God Mode** prevents damage to your Arwing. **Unkillable** lets your shield take damage while keeping the Arwing alive.
- **Infinite Wingman Health** keeps Slippy, Falco, and Peppy at full health.
- **Infinite Bombs** replenishes your bombs. **Infinite Lives** preserves your spare lives. **Laser Upgrade** lets you choose single, twin, or hyper lasers.
- The same page includes **Touch of Death**, **Speed**, and the **Increase Hits** and **Decrease Hits** buttons for the mission hit counter.

The first debug screen also includes mission actions such as **End Mission** and **Warp**.

### PS5 display settings

The four display controls are at the bottom of the first debug screen.

- **Render Resolution** sets the resolution the game renders at, either **720p** or **1080p**.
- **TV Output Resolution** and **TV Refresh Rate** cycle through the output modes BRPS64 supports on your connected display.
- **Frame Target** offers **30, 60, or 120 fps**. The same row shows the measured frame rate when available. The base PS5 campaign was tested at **1080p with a 60 fps target**.

## Performance and known issues

| Console | Gameplay test | Display | Average FPS |
| --- | --- | --- | ---: |
| Base PS5 · 13.60 | Macbeth after the collision physics update | 1080p | **59.8** |

The 1.1.0 development test recorded **23,280 frames in 389.45 seconds** of active vehicle gameplay. This average covers Macbeth only. Menus and loading screens are excluded.

Macbeth could run in slow motion as the train dropped boulders, even when the FPS counter stayed high. The physics update reduces the time spent calculating collisions. The renderer also prepares costly shaders earlier and keeps lower-resolution textures visible while full-resolution textures load.

Earlier testing completed a seven-mission Normal campaign. Cinematics can still dip below the frame target, and some textures may take time to sharpen. Campaign co-op uses a shared screen. Split-screen battles remain untested.

## Report a bug

If BRPS64 crashes, freezes, or stops during setup, describe what was on screen and the last action before it happened. Include your PS5 model, firmware, and BRPS64 release if you know them. You can file a report even if the console didn’t write a log. [Report a bug](https://github.com/geeohgeesus/BRPS64/issues/new?template=bug_report.yml) · [Existing reports](https://github.com/geeohgeesus/BRPS64/issues)

To find a log, open `/data/BRPS64/logs/` with the file manager or FTP client you use for your PS5.

- After a **crash back to Home**, copy the `crash-<number>.log` whose modification time matches the crash.
- For a **freeze or a failed build**, or if the crash file is missing, copy the part of `boot.log` from the affected run. Each launch adds a new `0.000 [boot] logger open` line.

Drop the file into **Crash or session log** on the issue form, or paste the relevant lines. Reports and attachments are public, so remove any personal details before posting.

## Building from source

The developer guide covers building the player on Linux or WSL. The shell build produces the `PPSA96464/` folder used in the release. [Developer build guide](BUILD-ON-WSL.md)

```sh
python3 -m builder build --shell --out out/runtime-only
```

<details>
<summary>Desktop comparison build from your backup</summary>

Developers can also run the translator on Linux or WSL to compare its output with a console build. Keep personal game output in its own directory.

```sh
python3 -m builder identify /path/to/your-backup.nup
python3 -m builder build --nup /path/to/your-backup.nup --lift --shaders --out out/local-game
```

</details>

## Credits and license

BRPS64 adds on-console game detection, automatic builds and resume support, DualSense controls and prompts, graphics-memory and frame-pacing changes, mission-menu additions, and original artwork. The following projects and contributors provide the game recompiler, compiler tools, and PS5 platform.

| Who | What their work made possible |
| --- | --- |
| [@SerenityG4K](https://github.com/SerenityG4K) and the SpaceAnimalsRecomp contributors | Created and maintain the *Star Fox* recompiler that BRPS64 builds on. BRPS64 uses its AArch64-to-C++ translator, shader translator, Vulkan renderer, audio mixer, and game runtime. [SpaceAnimalsRecomp](https://github.com/SerenityG4K/SpaceAnimalsRecomp/tree/c2b720d306d9d84173713f5d8e90ad5f6e8140f2) |
| [@Elenedeath](https://github.com/Elenedeath), [@sKuhLight](https://github.com/sKuhLight), [@razzamatazm](https://github.com/razzamatazm), and [@MagicBeanDev](https://github.com/MagicBeanDev) | On the upstream desktop port, Elenedeath worked on Linux support, shader speed, loading, and launcher controls. sKuhLight added mouse support. razzamatazm built the in-game menu, drawing on MagicBeanDev’s menus. SerenityG4K also credits Anthropic’s Claude Code for work under their direction. [Upstream acknowledgments](https://github.com/SerenityG4K/SpaceAnimalsRecomp/tree/c2b720d306d9d84173713f5d8e90ad5f6e8140f2#credits) |
| [@exploitizm](https://github.com/exploitizm), the Pit Stop contributors, and Adrià ([@adriadam10](https://github.com/adriadam10)) | BRPS64 adapts Pit Stop’s in-memory Clang and LLD interfaces to compile and link the game on PS5. Its SHA-256 implementation verifies backup data. Adrià created mkw-recomp and is the copyright holder named in the MIT notice for those sources. [Pit Stop compiler](https://github.com/exploitizm/mkw-pit-stop/tree/e8981af888beb625ccd93f9aa3b579444aff2521/ps5build) · [Checksum code](https://github.com/exploitizm/mkw-pit-stop/blob/e8981af888beb625ccd93f9aa3b579444aff2521/ps5link/sha256.c) · [mkw-recomp](https://github.com/adriadam10/mkw-recomp) |
| [@Cloudiny](https://github.com/Cloudiny) | Packaged the PS5 build kit published with the Donkey Kong Bananza port. BRPS64 uses its cross-compiler, startup code, C runtime, and Radeon Vulkan driver. [PS5 kit release](https://github.com/Cloudiny/dkb-ps5-recomp/releases/tag/ps5-kit-v1) |
| [@mihawk-99](https://github.com/mihawk-99), BlackBearReloaded, and the Mesa contributors | Mihawk’s PS5 Vulkan platform and PS5 Mesa port supply the graphics stack. Mesa’s RADV driver runs the renderer on the PS5 GPU. BlackBearReloaded wrote the original native-app boilerplate the platform builds on. [PS5 Vulkan credits](https://github.com/mihawk-99/PS5_Vulkan/blob/7f492b4c6f67a4e8c8c67a4272cfeef22abea9cc/NOTICE.md) · [PS5 Mesa](https://github.com/mihawk-99/PS5_Mesa) |
| John Törnblom ([@john-tornblom](https://github.com/john-tornblom)) and [@ps5-payload-dev](https://github.com/ps5-payload-dev) | The public PS5 SDK and PacBrew tools underpin the kit. The build uses Mihawk’s SDK fork for the PS5 platform layer. [PS5 SDK](https://github.com/ps5-payload-dev/sdk) · [PacBrew](https://github.com/ps5-payload-dev/pacbrew-repo) · [SDK fork](https://github.com/mihawk-99/PS5_PayloadSDK) |
| VoidWhisper and [@drakmor](https://github.com/drakmor) | VoidWhisper created ShadowMount. Drakmor developed ShadowMountPlus. The launcher registers BRPS64 on the PS5 Home screen and mounts its folder at launch. [ShadowMountPlus credits](https://github.com/drakmor/ShadowMountPlus#credits) |

**Libraries and artwork**

- The LLVM contributors provide Clang and LLD, the C/C++ runtime, and unwinding support. The Python Software Foundation and CPython contributors provide the embedded interpreter that runs the translators. Khronos supplies glslang for compiling translated shaders to SPIR-V and the Vulkan headers used by the renderer. [LLVM](https://github.com/llvm/llvm-project) · [CPython](https://github.com/python/cpython) · [glslang](https://github.com/KhronosGroup/glslang) · [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers)
- Oliver Kowalke’s Boost.Context assembly switches tasks in the PS5 scheduler. The Zstandard team’s decompressor reads compressed entries from your backup. [@olk](https://github.com/olk) · [Boost.Context](https://github.com/boostorg/context/tree/boost-1.88.0) · [Zstandard](https://github.com/facebook/zstd)
- Jeremy Tribby and the Barlow authors designed the typeface used on the BRPS64 loading screen. Pillow, Intel’s ISPC Texture Compressor, and Rudolf Kolbe’s Python bindings prepare the BRPS64 artwork for the console. [@jpt](https://github.com/jpt) · [Barlow](https://github.com/jpt/barlow) · [Pillow](https://github.com/python-pillow/Pillow) · [Intel’s compressor](https://github.com/GameTechDev/ISPCTextureCompressor) · [@K0lb3’s bindings](https://github.com/K0lb3/ispc_texcomp_py)

The full credits list the smaller components too, including the allocator, FreeBSD headers, hashing routines, Unicode data, and desktop build tools. The player includes those notices and license texts in `PPSA96464/legal/`. GPL version 3 applies to the combined work. [Full credits](NOTICE.md) · [Project license](LICENSE)

*Star Fox* belongs to Nintendo. PlayStation, PS5 and DualSense are trademarks of Sony Interactive Entertainment. BRPS64 is an independent community project.
