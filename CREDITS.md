# Credits and attribution

## 中文致谢

本仓库基于 **allenmonkey970** 的原始项目
[LET IT DIE cheat menu (offline)](https://github.com/allenmonkey970/Let_it_die_cheat_menu)（GPL-3.0）。
感谢原作者提供原始模组、钩子/菜单设计和存档助手基础。本分支只是在其基础上做了 5.0.8 适配、功能补充和性能清理；
分支特有的问题请不要反馈给原作者。完整中文说明见 [README.zh-CN.md](README.zh-CN.md)。

## Original project

This repository is a modified community fork of:

- **LET IT DIE cheat menu (offline)** — <https://github.com/allenmonkey970/Let_it_die_cheat_menu>
- Author / maintainer: **allenmonkey970** (<https://github.com/allenmonkey970>)
- License: GNU General Public License v3.0

Thank you to allenmonkey970 for designing and publishing the original in-game overlay, its hook
architecture, the item-locker/fighter save workflow and the save-helper foundation. This fork builds
directly on that work.

## Changes in this fork

- game 5.0.8.0.0 offset updates and compatibility fixes;
- additional features (mushrooms, R&D no-consume, Fireball Baton power-up hold, sticker runtime
  extras, optional intro skipping, expanded diagnostics/settings);
- 2026-12-17 performance clean-up: removed diagnostic file writes from per-call hot paths, cached
  the runtime sticker array and pre-deduplicated sticker type lookups; see commit history and
  `src/ue3.cpp`.

Fork-specific bugs are the responsibility of this fork's maintainers, not the original author.

## Third-party libraries

- **Dear ImGui** — Omar Cornut and contributors, MIT; <https://github.com/ocornut/imgui>
- **MinHook** — Tsuda Kageyu and contributors, BSD-2-Clause; <https://github.com/TsudaKageyu/minhook>

Bundled source and license texts are under `third_party/`.

## Trademarks

LET IT DIE and related names are trademarks or registered trademarks of their respective owners.
This is an unofficial fan-made mod for the offline edition and is not affiliated with or endorsed
by the game's publishers/developers or by the original mod author.
