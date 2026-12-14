# Barrel Roll PS64

Barrel Roll PS64 (BRPS64) brings SerenityG4K’s SpaceAnimalsRecomp to PlayStation 5. The PS5 reads the player’s own supported Star Fox backup, translates the game, compiles the shaders and launches the result. BRPS64 adds the on-console setup, PS5 runtime adaptations, DualSense controls and changes to the game’s own mission debug menu. The player uses Mario Kart World Pit Stop’s integration with the Clang compiler and LLD linker, along with Pit Stop’s backup checksum code. [Component credits and licenses](NOTICE.md)

## Project status

BRPS64 recompiled a supported backup directly on a base PS5. That build completed a Normal campaign at 1920 × 1080 with a 60 fps target. The route was Corneria, Meteo, Fichina, Sector X, Macbeth, Bolse and Venom. The run used six mission cheats. All three wingmen finished with full health. After a renderer change, the same console-built game also completed a separate Corneria test with the same six cheats.

## Known issues

The opening cutscene drops below the 60 fps target when the fleet comes into view from the cockpit. At 1080p on a base PS5, the slowest 360-frame stretch averaged 23.7 fps in one run and 24.7 fps in another.

The first campaign showed black terrain in parts of Corneria. The renderer logged skipped draws for 56 shader variants on that run. An updated player allowed shader compilation to use available shared memory. A second run through Corneria reached the mission report with zero logged shader skips, including the stretch where the first run lost terrain and lighting. Some visible textures still waited for memory. The updated renderer has been tested through Corneria, and coverage of the other missions comes from the earlier full campaign.

## First run on PS5

For the folder installation tested on PS5, extract the player ZIP and place its `PPSA99255` folder at `/data/homebrew/PPSA99255`. Put your supported decrypted `.nup` in `/data/sar-ps5/backups/` or on a USB drive. Open **BRPS64** from Home. On a fresh installation, the backup picker opens automatically. Use the D-pad and X to choose your file.

The review screen shows how many files the backup contains and their total size. Choose **Prepare game files**. The PS5 verifies the backup, translates the game and builds the player’s copy. For an uncompressed game archive, setup checks its full SHA-256 and the game reads assets directly from the selected backup. Keep that file in place while playing. Setup extracts compressed archives to the console.

Circle cancels preparation. Choosing the same backup again verifies completed files and resumes interrupted raw copies.

## Developer build

Use a backup you own in the supported decrypted `.nup` format, version 2.0.0 (v131072). The title and game build output produced from that backup are for the player’s own installation.

From the repository root, follow the Linux or WSL toolchain setup and run the build. [Developer build guide](BUILD-ON-WSL.md)

```sh
python3 -m builder identify /path/to/your-backup.nup
python3 -m builder build --nup /path/to/your-backup.nup --lift --shaders
```

For a release, distribute the player title folder, `out/runtime-only/PPSA99255/`. A shell build ignores previously compiled game objects. Other folders in a reused output directory can still hold a developer’s personal game files.

```sh
python3 -m builder build --shell --out out/runtime-only
```

## Controls

During a mission, pause with Options and tap the touchpad to open the native debug menu. In Arwing Settings, turn on Infinite Wingman Health to protect Slippy, Falco and Peppy from damage.

## Source and credits

The repository contains source, patches, build scripts, generated-art code, and synthetic tests. Game backups, game assets, translated game shaders, and locally recompiled game code belong on the player's device.

The PS5 package carries the component credits and license texts in its `legal` folder. [Credits and third-party notices](NOTICE.md) · [Project license](LICENSE)
