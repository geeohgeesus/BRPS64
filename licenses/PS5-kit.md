# What this kit is made of

Built from PS5_Longshot 9ab25050f665. No part of it comes from a game.

| Part | From | Licence |
|---|---|---|
| obj/host_*, obj/vk_* | Longshot's runtime and Vulkan back end (MagicBeanDev/Longshot, with PS5_Hookshot's port), Eden's shader recompiler, sirit, suyu's texture decoders, Dear ImGui | GPL-3.0 (Dear ImGui: MIT) |
| obj/opus_* | libopus 1.5.2 | BSD-3-Clause |
| obj/mihawkgen_*, title/framegen | PS5_MihawkGen c57232a9f16b | GPL-3.0-or-later |
| obj/lsfg_* | Lossless Scaling's frame generation on Vulkan (third_party/lsfg and gpu/vk/lsfg: PS5SX2's port of the Eden emulator's lsfg-vk); its shaders are read from the player's own Lossless.dll, not shipped | GPL-3.0-or-later |
| lib/libvulkan_radeon.ps5.a | Mesa's RADV built by PS5_Vulkan 7f492b4c6f67 from PS5_Mesa | MIT |
| lib/libav*.a, libswscale.a | FFmpeg | LGPL-2.1-or-later |
| lib/libdav1d.a | dav1d | BSD-2-Clause |
| lib/libzstd.a | zstd | BSD-3-Clause |
| lib/libclang_rt.builtins-x86_64.a | LLVM compiler-rt | Apache-2.0 with LLVM exceptions |
| sdk/, link/, obj/app_crt.o, title/sce_module/libc.prx | ps5-payload-sdk and PS5_Vulkan's platform layer | GPL-3.0 |
| src/ | Longshot's lifter (nx2), runtime sources (host) and a64-kit | GPL-3.0 |

The sources are in the PS5_Longshot repository at the revision above and in the projects named.
