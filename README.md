# LET IT DIE Offline Mod Menu — 5.0.8 community fork

> **中文文档：** [README.zh-CN.md](README.zh-CN.md)（完整中文说明、安装步骤与致谢）

An in-game mod menu for the **offline / single-player edition of LET IT DIE** (Windows x64, Direct3D 9).
It is a `dinput8.dll` proxy that draws a Dear ImGui overlay inside the game.

> **Credits first:** this project is a community fork of
> [LET IT DIE cheat menu (offline)](https://github.com/allenmonkey970/Let_it_die_cheat_menu) by
> [**allenmonkey970**](https://github.com/allenmonkey970). The original author created the mod, the
> original hook/menu design and the save-helper foundation. Many thanks to them for publishing their
> work under GPL-3.0. This fork modernises the offsets for game version 5.0.8.0.0 and adds fixes,
> extra features, and performance clean-up; it is not affiliated with or endorsed by the original
> author, and fork-specific bugs should not be reported to them.

## Compatibility

- **Tested game version:** LET IT DIE offline **5.0.8.0.0** (64-bit Windows, `BrgGame-Steam.exe`).
  Offsets are version-specific; a game update can break hooks or save editing.
- The upstream project targeted 5.0.1. Older/newer builds are not guaranteed to work.
- Windows 10/11 x64. Python 3 is required for the save helper (persistent edits). Python 3 + Pillow
  are only needed if you want to generate the optional item-icon catalogue locally.
- **Offline / single-player use only.** Do not use it where other players are affected.

## What is in this fork

Compared with the original 5.0.1 project, this fork includes:

- Updated 5.0.8 offsets for the UE3 bridge, save editing and R&D hooks.
- **Cheats tab:** infinite durability, ammo and stamina (player-only logic); add Kill Coins, SPLithium,
  Bank funds, SPLithium Tank, Bloodnium or TDM Points (using the game's own natives and limits).
- **Optional toggles:** hold an already active Fireball Baton strengthened phase, R&D material
  no-consume, skip opening logos.
- **Items tab:** searchable item picker with icons and names when the optional catalogue is built.
  "Send to Coin Locker" queues a persistent save edit; "Try it on now" is a temporary preview.
- **Fighter tab:** raise fighter grade / max stats; applied by the save helper after the game exits.
- **Mushrooms tab:** enumerate mushrooms, attach cooked effects, choose infinite-duration effects,
  auto-apply a saved selection on the next character, and `F8` for quick apply.
- **Sticker tab:** choose the real 9-slot sticker list and append runtime **extra stickers** beyond
  the native grid. Extras are runtime-only (not written to the save) and are exposed to equipment
  and skill-type checks through the hooks in `src/ue3.cpp`. Large extra lists are memory-only use-at-
  your-own-risk; keep a backup and avoid extreme lists.
- **Settings tab:** borderless option, diagnostics, save-helper configuration and persistent settings
  in `lid_mod/settings.ini`.
- **Performance clean-up (2026-12-17):** removed per-call diagnostic file logging from the hot
  ProcessInternal / ProcessEvent paths, cached the runtime sticker array, and pre-deduplicated
  sticker type lookups. This removes unnecessary main-thread I/O and copies during gameplay.
- **dgVoodoo / Special K:** optional external Direct3D wrappers can be used alongside the mod, but
  they are not bundled or required. With dgVoodoo, keep a real hidden window available for the
  overlay's probe device (the code already creates one); see comments in `src/dllmain.cpp`.

## Controls

- **Insert**: open / close the menu. While open, the game receives no mouse/keyboard input from the
  overlay and ImGui draws its own cursor.
- **F8**: apply the saved mushroom selection immediately (no menu).
- Persistent edits (locker items, fighter grade/stats) are written by the Python save helper after
  the game exits. Back up your saves before using them.

## Repository layout

```
src/                  C++ source for dinput8.dll (mod overlay, UE3 hooks, save queue, RPC)
db/                   Python save helper / save codec / fighter editor
tools/                Optional item-icon atlas builder
assets/               Placeholder README only; extracted game assets are NOT included
third_party/          Vendored Dear ImGui and MinHook sources with their licenses
build_mingw.ps1       Verified MinGW-w64 build script
build.bat             Convenience wrapper for build_mingw.ps1
deploy.ps1            Copies build output + helper scripts into your game folder
rpc.sh                Optional loopback-file RPC client for automation
LICENSE               GPL-3.0 (inherited from upstream)
CREDITS.md            Attribution details
```

No game files, extracted item tables/icons, save files, runtime logs, settings containing personal
IDs, or compiled binaries are included in the source tree.

## Build from source

Verified toolchain: **MinGW-w64** (WinLibs / UCRT POSIX, `g++` with C++17). The original project used
MSVC; this fork currently builds and runs with MinGW-w64. `build.bat` from upstream is replaced by a
wrapper that invokes the PowerShell script.

1. Install MinGW-w64 (for example WinLibs) and make sure `g++`/`gcc` are in `PATH`.
   If they are not in `PATH`, pass the `bin` directory explicitly:
   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File .\build_mingw.ps1 -MinGW "C:\path\to\mingw64\bin"
   ```
2. From the repository root run:
   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File .\build_mingw.ps1
   ```
   Output: `build\dinput8.dll`.
3. The vendored dependencies are already in `third_party/` (Dear ImGui 1.91.x, MinHook 1.3.3; see
   their license files). No submodule checkout is required for the files used by the build.

## Install

Use the prebuilt DLL from the **Releases** page if one is available, or build it yourself.

1. **Close the game.**
2. Back up your `Savedata` folder first.
3. Copy `dinput8.dll` into:
   ```
   <your LET IT DIE folder>\Binaries\Win64\dinput8.dll
   ```
4. Copy the save-helper scripts (`db\lid_save.py`, `db\lid_fighter.py`, `db\lid_apply_queue.py`) into:
   ```
   <your LET IT DIE folder>\Binaries\Win64\lid_mod\tools\
   ```
   `deploy.ps1 -Game "<your LET IT DIE folder>"` does steps 3–4 for you after you build (or if you
   place `build\dinput8.dll` from the source build).
5. Python 3 is needed for persistent save edits. The mod looks for `pythonw.exe` automatically
   (standard Python install locations); if it cannot find it, set `[save_helper] python=` in
   `Binaries\Win64\lid_mod\settings.ini` to your `pythonw.exe` path.
6. Launch the offline game and press **Insert**.

### Optional item catalogue (Items tab)

The item table and icon atlas are **not redistributed** because they are derived from the game's
content. Generate them locally for your own install:

1. Export the `UI_Icon_PT_*` textures from your own game as described in `assets/README.txt` (or
   simply skip this step if you only need the cheats/mushroom/sticker/fighter tabs).
2. Run:
   ```powershell
   python -I tools\build_item_index.py --game "<your LET IT DIE folder>" --icons "<your icons folder>"
   ```
   It writes `assets\items.tsv`, `assets\icons_atlas.png` and `assets\README.txt`.
3. Copy those generated files into `Binaries\Win64\lid_mod\`.

## Usage notes & safety

- **Back up `Savedata\` before using any save-editing feature.** The helper makes its own timestamped
  backups next to the save and writes atomically, but you should keep your own copy too.
- A wrong game update or an unstable toolchain can break hooks; if the overlay crashes, remove
  `dinput8.dll` from `Binaries\Win64` to restore the vanilla launch path.
- Runtime extra stickers are intentionally not written into the save; do not expect them to persist
  after closing or to appear in the game's native sticker grid.
- Offline only. Do not use this in multiplayer or to affect other players.

## Configuration

On first launch the mod creates `Binaries\Win64\lid_mod\settings.ini` with the current options
(debug/diagnostic logging from the old development builds is disabled in this release). Do not share
your `lid_mod` runtime folder publicly: it can contain game/account-related runtime data such as
your generated sticker lists and helper logs. The repository's `.gitignore` excludes runtime logs,
settings, saves, generated assets and build outputs.

## Privacy

This repository contains only source code and documentation. It intentionally excludes:

- save files, Steam IDs, account names, personal paths or machine names;
- runtime logs or `settings.ini` from a player's machine;
- extracted game art, item tables or other proprietary game content;
- compiled DLLs in the git tree (use Releases or build locally).

## License and credits

- This fork and the upstream project are licensed under **GNU GPL-3.0**; see [LICENSE](LICENSE).
- Original project: [allenmonkey970/Let_it_die_cheat_menu](https://github.com/allenmonkey970/Let_it_die_cheat_menu)
  by **allenmonkey970** — thank you for the original mod and for making it open source.
- [Dear ImGui](https://github.com/ocornut/imgui) (MIT) and
  [MinHook](https://github.com/TsudaKageyu/minhook) (BSD-2-Clause), vendored with their own
  licenses in `third_party/`.
- LET IT DIE is a trademark of its respective owners (GungHo Online Entertainment / Grasshopper
  Manufacture and affiliates). This project is unofficial and not affiliated with or endorsed by
  them or by the original author.

See [CREDITS.md](CREDITS.md) for a fuller attribution note.
