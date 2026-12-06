# Sky Recomp Co-op - Online Co-op for Skyward Sword HD

**Sky Recomp Co-op** is a fork of [Sky Recomp](https://github.com/Apolinario-coder/SkyRecomp) (a native PC recompilation of *The Legend of Zelda: Skyward Sword HD*) that adds **online two-player co-op**. Each player runs their own game and their own save, and the two games stay in step: you see each other in the world, and what one player does counts for both.

**Status: alpha, in active playtesting.** Things go wrong, and enemy and object sync are still being built a piece at a time. **Back up your saves first**: joining merges the host's progress into your save permanently.

## Download

The latest build is on the [Releases page](https://github.com/TrofishDotRPM/SkyRecomp/releases) ([alpha 1](https://github.com/TrofishDotRPM/SkyRecomp/releases/tag/coop-alpha-1)). Both players need **the same build**: a different one is refused when connecting. You need your own *Skyward Sword HD* (v1.0.0); no game files are included.

| Package | For | What's inside | How to start |
| --- | --- | --- | --- |
| `SkyRecomp-coop-<version>-windows-x64.zip` | Windows 10/11, 64-bit | The whole of Sky Recomp with co-op: the game runtime, its libraries (SDL3, FFmpeg, shaderc), the tool that builds the game code from your copy of the game (`skygen`) and its compiler, the font, icon and licences | Unzip anywhere and run `Sky Recomp` |
| `SkyRecomp-coop-<version>-bazzite-x86_64.tar.gz` | Bazzite / Fedora 45, x86-64 | The co-op `skyrecomp` runtime, `README-COOP.txt` (setup in brief), `COOP.md` (the [co-op guide](docs/coop.md)), the font, icon and licences | Install the official [Sky Recomp v2.1.0](https://github.com/Apolinario-coder/SkyRecomp/releases) and start it once with your game (it builds the game code this uses), then unpack and run `./skyrecomp` |

The Linux build needs Fedora 45's FFmpeg, so it won't start on Fedora 44 (update Bazzite first). It has been played on Steam Deck under Bazzite.

| Two players in Skyloft | Each Link with its own shadow |
| --- | --- |
| ![Two Links, one red and one blue, standing together in Skyloft](docs/coop-two-links.jpg) | ![The two Links from above, each with its own shadow](docs/coop-shadows.jpg) |

## What co-op adds

- **See each other**: the other player is a real Link in the world, in the colours they picked (see [Character customization](#character-customization)), with their pose, sword, shield and shadow, and their name above them. They're hidden during most cutscenes.
- **Loftwings in the sky**: the other player's bird flies in their colours, and stays visible when they fall off it or call it in to catch them. Tornados are the same in both games.
- **Shared progress**: items and upgrades, heart pieces, story and dungeon flags, dungeon maps and keys (not yet tried in a dungeon), monster parts, rupees and pouch items from chests, and chests opening live in front of you. Health, stamina, spending and heart containers stay each player's own.
- **Joining catches you up**: the joining player gets a one-time copy of the host's items and progress.
- **Shared enemies**: the joining player's enemies follow the host's (position, AI state, animation), damage from both players adds up, and kills count for both. Every regular enemy type is built in; tested so far: Keese, Chuchus, Deku Babas, Bokoblins, Remlits, Octoroks, Guays, Moblins and Gekos. See the [enemy notes in the co-op docs](docs/coop.md).
- **Breakable objects** (new in alpha 1): a pot, crate or barrel one player breaks breaks in the other's game too, and each player gets their own drops.
- **Bosses and Silent Realms are solo**: each player takes them alone; nothing is shared while you're in one.
- **"Wait for me!"**: a button in the Co-op tab that takes you to the other player when you're in the same area.
- **Online play**: host or join from the in-game menu (F1 > Co-op > Online). Direct connection with automatic port forwarding (UPnP) and a password; no relay server.

## Character customization

Each player makes their Link their own, and the other player sees it. Open the menu (F1) and go to the **Customize** tab, next to Co-op. The menu stays to the left with the game undimmed, so your Link shows each change as you pick it.

- **Link**: hair, eyes, earrings and skin.
- **Skyloft clothes** (the outfit you start in): shirt, shirt details, tabard, tabard design, trousers, boots and belt.
- **Classic tunic** (the green Knight's uniform): tunic, hat, undershirt, gloves, trousers, boots and belt.

Each part has a colour wheel, a row of quick colours (red, orange, yellow, green, teal, blue, navy, purple, pink, brown, black, grey, white) and **Original** for the game's own colour. Each page also has an **All original** button. Your colours are sent to the other player when you connect and whenever you change them, so you can tell each other apart at a glance (red and blue in the pictures above). Your **name**, set in the Co-op tab, is shown above your Link on their screen. Everything is saved in `skyrecomp.ini`.

## Not synced yet

- Grass cutting and pushable blocks.
- Townspeople who wander, and quest steps (a quest NPC reacts only to the first player who completes a step).
- In some cutscenes the other player or their Loftwing still shows, or their face is missing.
- Steam Deck: the right touchpad doesn't respond (the right stick works).

Setup, how it works and the full list of known gaps: [docs/coop.md](docs/coop.md).

---

## About Sky Recomp

**Sky Recomp** is a native cross-platform port (**Windows**, **Linux**, and **macOS**) based on static AArch64 -> C recompilation of *The Legend of Zelda: Skyward Sword HD*. Everything below is from the original project; the co-op work above is played mostly on Linux (Bazzite / Fedora, and Steam Deck), with Windows builds made by CI.

**Development status: experimental.** Full-game stability has not been established. Crashes, menu freezes and rendering differences are still being investigated. Use the [diagnostic log](docs/diagnostics.md) to report a problem; see the [review of reported issues](docs/video-review.md) for confirmed changes and remaining checks.

Source folders and local runtime files are described in [Repository layout](docs/repository-layout.md).

> [!IMPORTANT]
> **No game files are included.** Sky Recomp requires your own legally obtained copy of the game files for *The Legend of Zelda: Skyward Sword HD* (**v1.0.0**, without updates).
> Instructions on how to obtain these files will **NOT** be provided.
> This project consists exclusively of the open-source static recompiler tooling, compatibility layers, and the native runtime.

![The Legend of Zelda: Skyward Sword HD running natively on PC](docs/gameplay.png)

---

## Port Features

- **Native C/C++ Execution**: This is NOT an emulator (no JIT or dynamic interpretation). Guest AArch64 (ARM64) machine instructions are statically decompiled and lifted to native C code (`-march=x86-64-v3` with AVX2 and FMA, or native ARM64 on Apple Silicon).
- **Multi-Platform Support**: Runs natively on:
  - **Windows**: Windows 10/11 (64-bit) with Vulkan 1.3+.
  - **Linux**: Ubuntu, Fedora, Arch, Steam Deck / SteamOS with Vulkan 1.3+ and standalone AppImage distribution.
  - **macOS**: Apple Silicon (M1/M2/M3/M4) and Intel Macs running macOS 11.0+ via native Metal 3 and MetalFX upscaling.
- **High-Performance Graphics Backends**: Shaders and rendering commands are translated directly into optimized **Vulkan 1.3/1.4** pipelines (Windows and Linux) and native Apple **Metal 3** (macOS).
- **1:1 Virtual Memory Layout**: The runtime reserves a 12.5 GB virtual address window matching the 39-bit guest address space, enabling pointer operations with zero address-translation overhead.
- **SDL3 Input & Controller Support**: Seamless support for modern gamepads (Xbox, DualSense/DualShock, Nintendo Pro Controller) and keyboard/mouse. Includes standard button-controls mapping (right stick sword combat).
- **Mouse Camera and Combat**: Optional mouse look, directional sword clicks, shield targeting and ranged item aiming. See the [keyboard and mouse guide](docs/mouse-controls.md).
- **60 FPS Default**: Supports native resolutions and ultrawide displays. Performance depends on the hardware, scene and shader compilation; a constant 60 FPS is not guaranteed.
- **Experimental 120 FPS Mode**: Choose **Video > Frame rate > 120 FPS** in the in-game settings. The shared game clock adjusts to elapsed time while audio retains its own clock. 60 FPS remains the default; reaching 120 FPS depends on your hardware and settings.
- **Included 4K Textures and ReShade on Windows**: Extract the visual release and launch the game; no separate ReShade installer is required. **ESC > Video** lets you switch 4K textures and loaded ReShade effects while playing. Starting with ReShade disabled requires reopening the application to enable it. Ultra without motion blur is the default preset. See [visual pack details](docs/texture-packs.md).
- **In-Game Settings Menu**: Press **`ESC`** at any time while playing to open the overlay menu (adjust graphics, toggle fullscreen/windowed, change aspect ratio, audio volume, or quit).
- **Cross-Platform Mod Manager**: Dedicated **Mods** tab with one-click folder opening (`ShellExecute` on Windows, `xdg-open` on Linux, `open` on macOS), live rescan, individual mod enable/disable toggles, and LayeredFS priority reordering. Supports loose `romfs/` files and `romfs_metadata.bin`.
- **Embedded Setup GUI**: No batch scripts or command-line steps required. The standalone launcher GUI allows picking your game files folder on first launch and boots directly to PLAY on subsequent launches.

---

## Architecture & Pipeline

```
[ User-Provided Game Files Folder ]
                  │
                  ▼ (One-time setup in ~10s)
[ Local Game Data & Assets Directory ]
                  │
                  ▼ (Pre-compiled Native Recompiled Library)
[ skygame.dll (Win) / skygame.so (Linux) / skygame.dylib (macOS) ]
                  │
                  ▼
[ skyrecomp.exe / skyrecomp / Sky Recomp.app ]
                  │
                  ▼
[ Native Execution at 60 FPS (Vulkan / Metal) ]
```

---

## Getting Started

### System Requirements

| Specification | Windows | Linux | macOS |
|---|---|---|---|
| **OS** | Windows 10/11 64-bit | Glibc 2.35+ (Ubuntu 22.04+, Arch, Fedora, SteamOS) | macOS 11.0+ (15.0+ recommended) |
| **CPU** | x86-64 with AVX2 & FMA (Intel 4th Gen+, AMD Zen+) | x86-64 with AVX2 or ARM64 | Apple Silicon (M1+) or Intel AVX2 |
| **GPU** | Vulkan 1.3+ (NVIDIA 900+, AMD RX 400+, Intel Arc) | Vulkan 1.3+ (RADV, ANV, NVIDIA 515+) | Apple Metal 3 (MetalFX supported) |
| **RAM** | 8 GB minimum (16 GB recommended) | 8 GB minimum (16 GB recommended) | 8 GB unified memory or higher |
| **Storage** | ~15 GB free space | ~15 GB free space | ~15 GB free space |

### How to Play (Release Packages)
1. Download the release package for your operating system:
   - **Windows**: `Sky Recomp-<version>-windows.zip`
   - **Linux**: `Sky Recomp-<version>-linux-x86_64.AppImage` (or `aarch64`)
   - **macOS**: `Sky Recomp-<version>-macOS.dmg`
2. Prepare your legally obtained, uncompressed game files of *The Legend of Zelda: Skyward Sword HD* (v1.0.0).
3. Start Sky Recomp:
   - **Windows**: Run `skyrecomp.exe`.
   - **Linux**: Make executable (`chmod +x *.AppImage`) and run.
   - **macOS**: Open the `.dmg`, drag **Sky Recomp** to Applications, and open.
4. On the **Game Files** setup screen, click **Game files folder** and select your game files.
5. Click **Set up game files**.
   The launcher imports prepared files; it does not decrypt NSP/XCI images or accept console keys. See [game file setup](docs/game-files.md).
6. Click **PLAY** to start the game! (Press **`ESC`** at any time while playing to open the settings menu).

---

## Compiling from Source

- **Windows**:
  Ensure **MSYS2 UCRT64** with `clang`, `lld`, and `make` is installed. Run:
  ```bash
  make build/skyrecomp.exe
  ```
- **Linux**:
  See detailed instructions in [docs/BUILD-linux.md](docs/BUILD-linux.md).
  ```bash
  make build/skyrecomp
  make appimage
  ```
- **macOS**:
  See detailed instructions in [docs/BUILD-macos.md](docs/BUILD-macos.md).
  ```bash
  make deps
  make app
  make dmg
  ```

---

## Acknowledgments & Special Thanks

Sky Recomp was made possible thanks to the groundbreaking work of the **[LAS Recomp](https://github.com/peiikai/LASRecomp)** project by [@peiikai](https://github.com/peiikai) and contributors. Much of the architectural design, ARM64-to-C static recompilation pipeline, Maxwell NVN translation layer, Vulkan/SDL3 compatibility runtime, and launcher UI framework were originally developed by LAS Recomp and readapted for *The Legend of Zelda: Skyward Sword HD*. We extend our deepest gratitude to the LAS Recomp project and its community for proving the power and feasibility of native Nintendo Switch static recompilations.

---

## Credits

### Projects & Foundations
- **[LAS Recomp](https://github.com/peiikai/LASRecomp)** — Static recompiler architecture, NVN translation layer, Vulkan runtime, and launcher framework (MIT License).

### Visual Assets

- **[Henriko Magnifico](https://www.henrikomagnifico.com/zelda-skyward-sword-4k)** — Creator of the Skyward Sword 4K texture pack and supplied ReShade presets. All credit for the texture artwork and supplied presets belongs to Henriko Magnifico.

### Libraries and Tools
- **[SDL 3](https://libsdl.org)** — Windowing, event processing, gamepad bindings, and audio output (zlib license).
- **[FFmpeg](https://ffmpeg.org)** — Video and movie playback decoding using an LGPL configuration (LGPL 2.1+).
- **[Dear ImGui](https://github.com/ocornut/imgui)** — In-game overlay settings menu and launcher user interface (MIT License).
- **[Baloo 2 Font](https://github.com/EkType/Baloo2)** by Ek Type — Typography used across the launcher and menu (SIL Open Font License 1.1, `fonts/Baloo2-OFL.txt`).
- **[Vulkan Memory Allocator (VMA)](https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator)** — GPU memory management for Vulkan (MIT License).
- **[SMAA](https://github.com/iryoku/smaa)** by Jorge Jimenez, Jose I. Echevarria, Belen Masia, Fernando Navarro, and Diego Gutierrez — Subpixel Morphological Anti-Aliasing (MIT License).
- **[AMD FidelityFX Super Resolution 1 (FSR 1)](https://github.com/GPUOpen-Effects/FidelityFX-FSR)** — Spatial upscaler and sharpening filter, ported to GLSL (MIT License).
- **[shaderc](https://github.com/google/shaderc)** by Google — Online GLSL to SPIR-V shader compilation (Apache 2.0).
- **[Capstone Engine](https://www.capstone-engine.org)** — Disassembly framework for AArch64 binary analysis (BSD 3-clause).
- **[Unicorn Engine](https://www.unicorn-engine.org)** — CPU emulator framework used to evaluate and resolve indirect jump tables (GPL 2.0 / BSD).
- **[python-lz4](https://github.com/python-lz4/python-lz4)** — High-speed compression/decompression for Nintendo Switch NSO binaries (BSD 3-clause; LZ4: BSD 2-clause).
- **[envytools](https://github.com/envytools/envytools)** — NVIDIA GPU documentation used for the Maxwell shader translation layer.
- **[Switchbrew](https://switchbrew.org)** — Nintendo Switch technical documentation and system architecture references.

---

## Legal & License

Sky Recomp is an unofficial, community-driven fan project. It is not affiliated with, endorsed by, or sponsored by Nintendo. *The Legend of Zelda* and *Skyward Sword* are registered trademarks of Nintendo. **Game executables and original game data are not bundled.** Users must supply their own game files. Open-source dependencies, the launcher font and optional visual packs retain their authors' credits and applicable terms.

Sky Recomp's original code is licensed under the **[MIT License](LICENSE)**. Portions derived from [LAS Recomp](https://github.com/peiikai/LASRecomp) remain under the LAS Recomp copyright and license in **[LICENSE-LASRecomp](LICENSE-LASRecomp)**. Bundled and linked third-party components maintain their respective original licenses.

---

## Source Code of Bundled Third-Party Components

Release builds distribute pre-compiled binaries and dynamic libraries of open-source third-party dependencies. In compliance with open-source licensing requirements (LGPL, GPL, Apache 2.0, zlib, MIT, OFL), the corresponding source code for the exact versions bundled or used to build release artifacts is available at the links below:

| Component | Version | License | Source Code Repository / Download |
|---|---|---|---|
| **FFmpeg** (LGPL build, video decoding) | 9.0.2 | LGPL 2.1+ | https://ffmpeg.org/releases/ffmpeg-9.0.2.tar.xz |
| **SDL 3** | 3.4.18 | zlib | https://github.com/libsdl-org/SDL/releases/tag/release-3.4.18 |
| **shaderc** (GLSL to SPIR-V compiler) | 2026.4 | Apache 2.0 | https://github.com/google/shaderc |
| **libiconv** (character encoding conversion) | 1.19 | LGPL 2.1+ | https://ftp.gnu.org/pub/gnu/libiconv/libiconv-1.19.tar.gz |
| **GCC Runtime** (`libgcc`, `libstdc++`) | 16.2.0 | GPL 3.0 w/ Runtime Exception | https://gcc.gnu.org/ |
| **winpthreads** (mingw-w64 threading) | 14.0.0 | MIT / BSD | https://www.mingw-w64.org/ |
| **Baloo 2 Font** (SemiBold) | 1.640 | SIL OFL 1.1 | https://github.com/EkType/Baloo2 |
| **Dear ImGui** | 1.91.5 | MIT | https://github.com/ocornut/imgui/releases/tag/v1.91.5 |
| **Vulkan Memory Allocator (VMA)** | 3.1.0 | MIT | https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator/releases/tag/v3.1.0 |
| **xxHash** (texture pack lookup) | 0.8.3 | BSD 2-clause | https://github.com/Cyan4973/xxHash/releases/tag/v0.8.3 |
| **SMAA** | master (2013) | MIT | https://github.com/iryoku/smaa |
| **ReShade** (Windows visual release) | 6.8.0 | BSD 3-clause | https://github.com/crosire/reshade/tree/v6.8.0 |
| **Capstone Engine** (recompiler tooling) | 5.0.9 | BSD 3-clause | https://github.com/capstone-engine/capstone/releases/tag/5.0.9 |
| **Unicorn Engine** (recompiler tooling) | 2.1.4 | GPL 2.0 / BSD | https://github.com/unicorn-engine/unicorn/releases/tag/2.1.4 |
| **python-lz4** (recompiler tooling) | 4.4.5 | BSD 3-clause | https://github.com/python-lz4/python-lz4/releases/tag/v4.4.5 |

The Windows release libraries (`SDL3`, `shaderc`, `libiconv`, and runtime DLLs) are built via the MSYS2 UCRT64 toolchain environment ([MSYS2 Packages](https://packages.msys2.org)).
