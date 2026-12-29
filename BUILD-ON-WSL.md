# Building the BRPS64 player

These instructions build the BRPS64 player for release. To build the game on a PS5, place a supported decrypted backup beside `eboot.bin` and launch the player with ShadowMount. [Install and play](README.md#install-and-play)

## Linux build environment

Use Ubuntu 24.04 or WSL2 and Python 3.12. The embedded CPython runtime uses 3.12 bytecode. A Linux filesystem also gives the build tools the file and symlink semantics they expect.

```sh
sudo apt-get install python3.12-venv git patch make cmake ninja-build curl ca-certificates zstd unzip binutils clang libvulkan-dev libzstd-dev
python3.12 -m venv .venv
. .venv/bin/activate
python -m pip install -r requirements-artwork.txt -r requirements-lift.txt
python -m builder doctor
python -m builder fetch-upstream
```

BRPS64 pins SpaceAnimalsRecomp and Cloudiny’s PS5 kit in the repository. The build fetches the kit into `.deps/ps5-kit`. The kit supplies the cross compiler used on the developer’s machine, the C runtime for the console and the PS5 graphics driver. [Build pins](config/pins.json)

The kit identifies the PS5 Vulkan platform revision it used. That revision pins the PS5 SDK fork and the Mesa RADV driver source. [PS5 Vulkan platform](https://github.com/mihawk-99/PS5_Vulkan/tree/7f492b4c6f67a4e8c8c67a4272cfeef22abea9cc) · [PS5 SDK fork](https://github.com/mihawk-99/PS5_PayloadSDK/tree/b83202be73e930050e00de0f1b4d9ec46c0391bf) · [PS5 Mesa driver](https://github.com/mihawk-99/PS5_Mesa/tree/47e9eb61ee7e1112194557e1e047178562827bc6)

## On-console compiler dependencies

The player embeds its own PS5 builds of Clang and LLD 21.1.8, CPython 3.12.8 and glslang. It also needs the CPython headers, its target-specific `pyconfig.h`, and the glslang C interface. The four library checksums in the reference manifest identify the inputs used in the reviewed local build. [Console SDK manifest](config/console-sdk.json)

The source tree includes the PS5 compiler interface, scheduler, linker interface, shader bridge, CPython adaptations, and patches for the SpaceAnimalsRecomp translators. The player build compiles those sources, embeds the standard library modules it needs, and generates the compiler’s headers from the PS5 kit. [Project and dependency notices](NOTICE.md)

If you already have the reference developer archive, check its SHA-256 against the manifest and unpack its `console-sdk/` directory into `.deps/`. The regular PS5 release has these tools inside the app. This archive is for rebuilding that app. The full player CI job uses the same archive when the repository variable `BRPS64_SDK_RELEASE` names the release that carries it.

### Build CPython and glslang from source

Run these commands from the BRPS64 repository root with the PS5 kit in `.deps/ps5-kit`. CPython needs the PS5 changes in the supplied patch. The glslang target uses Khronos’s unmodified 16.6.0 release. These commands place both builds under `.deps/`. [CPython 3.12.8 source](https://github.com/python/cpython/tree/2dc476bcb9142cd25d7e1d52392b73a3dcdf1756) · [BRPS64’s PS5 patch](compiler/cpython-3.12.8.patch) · [glslang 16.6.0 source](https://github.com/KhronosGroup/glslang/tree/e1b562a8bed273a02f30b59b66a5d499793cede5)

```sh
git clone --depth 1 --branch v3.12.8 https://github.com/python/cpython.git .deps/cpython-src
git -C .deps/cpython-src apply "$PWD/compiler/cpython-3.12.8.patch"
python -m tools.build_console_python --source .deps/cpython-src --build .deps/cpython-ps5
git clone --depth 1 --branch 16.6.0 https://github.com/KhronosGroup/glslang.git .deps/glslang-src
python -m tools.build_console_glslang --source .deps/glslang-src \
  --build .deps/glslang-build --prefix .deps/glslang-ps5
```

### Assemble the developer SDK

Stage the two target libraries with the embedded compiler and linker. The example uses a previously built Clang/LLD object.

```sh
python -m tools.stage_console_sdk \
  --cpython-source .deps/cpython-src \
  --cpython-build .deps/cpython-ps5 \
  --glslang-include .deps/glslang-ps5/include \
  --glslang-lib .deps/glslang-ps5/lib \
  --compiler-object /path/to/native-compile-link.o
```

To build the Clang bridge from source, pass `--llvm-source /path/to/llvm-project`, `--llvm-build /path/to/ps5-llvm-build` and `--kit /path/to/ps5-kit` in place of `--compiler-object`. Pit Stop’s upstream LLVM build accepts the full public PS5 SDK containing `toolchain/prospero.cmake` through its `--sdk` option. That build applies three LLVM patches and produces the static LLVM, Clang and LLD libraries for the PS5. The staging script compiles BRPS64’s copies of Pit Stop’s in-memory interfaces against those libraries. [Pit Stop’s pinned PS5 compiler build](https://github.com/exploitizm/mkw-pit-stop/blob/e8981af888beb625ccd93f9aa3b579444aff2521/tools/ps5/build_clang_ps5.py)

The result is `.deps/console-sdk`. A local player build passed its package integrity check using fresh PS5 builds of CPython and glslang and the reference Clang/LLD object. The CPython build matched the reference set of configuration macros and archive members. Both glslang archives matched the reference object lists. Rebuilding the Clang/LLD object against freshly compiled LLVM libraries remains unverified.

## Build the game-free player

```sh
python -m unittest discover -s tests -v
python -m builder build --shell --out out/runtime-only
```

The app files are in `out/runtime-only/PPSA96464/`. This title folder contains the player executable, its C runtime, Home artwork, title metadata, diagnostic symbols and `legal/`. Package the clean build output from its parent directory so that the ZIP and top-level folder both match the PS5 title ID. Add a personal `.nup` to the extracted or installed player after packaging.

```sh
cd out/runtime-only
python3 -m zipfile -c PPSA96464.zip PPSA96464
```

Installed on the PS5, the player selects a backup, verifies it, compiles the game and keeps the result in the player’s data directory.

## Desktop comparison build

Developers can also build from their own decrypted `.nup` on Linux to compare translation results. The supported backup includes Star Fox update **1.2.0** (`v131072`), title ID `0400E88025B1A000`. This path requires space for game content, generated C++ objects and shaders. Keep its output private and separate from the distributable title folder.

The pinned upstream hooks file uses an older label for this same update. Its exact bytes are part of the CPU build cache key.

```sh
python -m builder identify /path/to/your-backup.nup
python -m builder build --nup /path/to/your-backup.nup --lift --shaders --out out/local-game
```
