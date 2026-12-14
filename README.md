<p align="center">
  <img src="artwork/barrel-roll.png" width="144" alt="BRPS64 barrel-roll icon">
</p>

<h1 align="center">BarrelRollPS64 (BRPS64)</h1>

<p align="center">Recompile and play your own <em>Star Fox</em> backup entirely on PlayStation 5.</p>

<p align="center">
  <a href="https://github.com/geeohgeesus/BRPS64/releases"><strong>Downloads</strong></a> ·
  <a href="#install-and-play">Install and play</a> ·
  <a href="#controls">Controls</a> ·
  <a href="#performance-and-known-issues">Performance</a> ·
  <a href="#credits-and-license">Credits</a>
</p>

## What you need

| Requirement | Details |
| --- | --- |
| Console | A PS5 that can launch folder-based homebrew. Tested on a base PS5 with ShadowMount. |
| Player download | `PPSA96464.zip` from the [releases page](https://github.com/geeohgeesus/BRPS64/releases) |
| PS5 Home tile | **BRPS64** · title ID `PPSA96464` |
| Your game backup | A decrypted `.nup` of *Star Fox* with update **2.0.0** (v131072), game title ID `0400E88025B1A000` |
| Tested display | 1920 × 1080 with a 60 fps target |

BRPS64 brings SerenityG4K’s SpaceAnimalsRecomp to PS5. The console verifies your backup, translates the game code, compiles its shaders and launches the result. The release contains the homebrew player. Game code, textures, music and other game assets come from your backup.

## Install and play

1. Download **`PPSA96464.zip`**. Extract it and copy the enclosed `PPSA96464` folder into `/data/homebrew/` on your PS5. The executable should be at `/data/homebrew/PPSA96464/eboot.bin`. The release includes `SHA256SUMS.txt` to verify the download.
2. Put your `.nup` in `/data/sar-ps5/backups/` or on a USB drive connected to the console.
3. Open **BRPS64** from Home. On first launch, choose **Internal backups** or your USB drive, then select the file. The **Backup ready** screen shows the detected update, file count and size.
4. Press **X** to start the build. The progress screen shows the current phase, file and percentage. At **Build complete**, press **X** to start the game.

For a backup containing an uncompressed game archive, BRPS64 verifies its full SHA-256 and reads the assets from it as you play. Keep that file at the same path and its drive connected. Setup extracts compressed game archives to the console.

<details>
<summary>Resuming setup or updating the player</summary>

Circle cancels setup. Selecting the same backup again verifies completed files and resumes interrupted raw copies. After a successful build, opening the tile loads the prepared game.

The player lives in `/data/homebrew/PPSA96464/`. The default build data and settings live in `/data/sar-ps5/`, and campaign saves live in `/data/sar-ps5/save/`. To update the player, close BRPS64 and replace its title folder with the one from the new ZIP.

</details>

## Controls

| Where | DualSense | Action |
| --- | --- | --- |
| Backup picker | D-pad up/down, then X | Choose a folder or backup |
| Backup picker | Triangle | Refresh the list after connecting a drive |
| Setup | Circle | Go back or cancel the current operation |
| In a mission | Options, then touchpad | Pause and open the game’s native debug menu |

The mission menu includes PS5 display controls. Under **Arwing Settings**, **Infinite Wingman Health** protects Slippy, Falco and Peppy.

## Performance and known issues

A base PS5 recompiled the game from a player-supplied backup and completed a seven-mission Normal campaign at 1080p with six mission cheats enabled. All three wingmen finished with full health. The route was Corneria, Meteo, Fichina, Sector X, Macbeth, Bolse and Venom.

| Area | What we observed |
| --- | --- |
| Opening cinematic | The fleet shot from inside the cockpit can drop to about 24 fps. The slowest 360-frame stretch averaged 23.7 and 24.7 fps on two runs. |
| Corneria terrain and lighting | The first campaign showed black terrain and logged skipped draws for 56 shader variants. A renderer update allowed shader compilation to use available shared memory. A repeat run with the same cheats reached the mission report with zero logged shader skips. |
| Texture loading | Some visible textures still waited for memory on the repeat run. The updated renderer has been tested through Corneria. The other six missions were tested in the earlier full campaign. |

## Building from source

To build the distributable PS5 player, follow the Linux or WSL toolchain guide and run the shell build. It produces the `PPSA96464/` title folder from the project sources and SDK. [Developer build guide](BUILD-ON-WSL.md)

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

- **SpaceAnimalsRecomp** by SerenityG4K and its contributors supplies the CPU and shader translators and the base game runtime. [SpaceAnimalsRecomp](https://github.com/SerenityG4K/SpaceAnimalsRecomp)
- **Mario Kart World: Pit Stop** contributes its on-console Clang and LLD integration and backup checksum code. Adrià created the upstream Mario Kart recompiler. The PS5 integration comes from exploitizm and the Pit Stop contributors. [Pit Stop](https://github.com/exploitizm/mkw-pit-stop)
- **BRPS64** adds the on-console setup and build workflow for this game, PS5 graphics-memory and frame-pacing changes, DualSense support, mission-menu additions and original artwork. The full credits identify the contributors and licenses for the PS5 graphics and build kit, compiler, libraries and font. [Component credits](NOTICE.md)

GPL version 3 applies to the combined work. The player ZIP carries the component notices and license texts in `PPSA96464/legal/`. *Star Fox* belongs to Nintendo. PlayStation, PS5 and DualSense are trademarks of Sony Interactive Entertainment. BRPS64 is an independent community project. [Project license](LICENSE)
