# LET IT DIE 离线版模组菜单 — 5.0.8 社区分支

[English README](README.md)

这是一个用于 **LET IT DIE 离线 / 单人版**（Windows x64、Direct3D 9）的游戏内模组菜单。
本体是一个 `dinput8.dll` 代理 DLL，使用 Dear ImGui 在游戏内绘制覆盖菜单。

> **首先感谢原模组作者：** 本项目是
> [LET IT DIE cheat menu (offline)](https://github.com/allenmonkey970/Let_it_die_cheat_menu)（作者
> [**allenmonkey970**](https://github.com/allenmonkey970)）的社区分支。
> 原项目、原始钩子/菜单设计和存档助手基础都来自原作者；感谢原作者以 GPL-3.0 开源。
> 本分支将偏移更新到游戏 5.0.8.0.0，增加了若干修复与功能，并做了热路径性能清理；
> 本项目与原作者无隶属关系，也不代表原作者认可本分支，分支特有的问题请不要反馈给原作者。

## 兼容性

- **已验证的游戏版本：** LET IT DIE 离线版 **5.0.8.0.0**（Windows 64 位，`BrgGame-Steam.exe`）。
  偏移与游戏版本绑定，游戏更新后钩子或存档编辑可能失效。
- 原上游项目针对 5.0.1；其他旧版/新版不保证可用。
- 需要 Windows 10/11 x64。存档助手（持久化修改）需要 Python 3；只有想本地生成物品图标目录时才需要 Python 3 + Pillow。
- **仅限离线 / 单人使用。** 不要在会影响其他玩家的环境中使用。

## 本分支包含什么

相比原始 5.0.1 项目，本分支包括：

- 适配 5.0.8 的 UE3 桥接、存档编辑和研发（R&D）钩子偏移。
- **作弊页：** 无限耐久、无限弹药、无限体力（仅对本地玩家生效）；增加击杀币、SPLithium、银行资金、SPLithium 储罐、血晶、TDM 点数（调用游戏自身接口并遵守游戏上限）。
- **可选开关：** 维持已激活的火球指挥棒强化阶段、研发不消耗材料、跳过开场 Logo。
- **物品页：** 可搜索的物品选择器（生成可选目录后带图标和名称）。"Send to Coin Locker" 将持久化修改排入存档队列；"Try it on now" 是临时预览。
- **战士页：** 提升战士 Grade / 拉满属性，由存档助手在游戏退出后写入。
- **蘑菇页：** 枚举蘑菇、附加料理后效果、选择无限持续时间效果、下次进入角色时自动附加已保存的选择，支持 `F8` 快速附加。
- **贴饰页：** 选择真实的 9 格贴饰列表，并在原生格位之外运行时追加**额外贴饰**。额外贴饰只在内存中生效（不写入存档），通过 `src/ue3.cpp` 中的钩子暴露给装备/技能类型检查。额外列表很长时属于仅内存使用、风险自负；请先备份，不要一次塞入极端数量。
- **设置页：** 无边框选项、诊断信息、存档助手配置；设置持久化在 `lid_mod/settings.ini`。
- **性能清理（2026-12-17）：** 从 ProcessInternal / ProcessEvent 热路径移除了每次调用都会写盘的诊断日志，缓存运行时贴饰数组，并预先对贴饰类型查重；减少游戏过程中的主线程 I/O 与重复拷贝。
- **dgVoodoo / Special K：** 可选地与外层 Direct3D 包装器一起使用，但本项目不包含也不要求它们。与 dgVoodoo 同用时，模组会为探针设备创建隐藏窗口（相关兼容代码见 `src/dllmain.cpp` 注释）。

## 操作

- **Insert**：打开 / 关闭菜单。菜单打开时，游戏不会收到覆盖层的鼠标/键盘输入，菜单会自绘鼠标指针。
- **F8**：立即附加已保存的蘑菇选择（无需打开菜单）。
- 持久化修改（硬币储物柜物品、战士 Grade/属性）由 Python 存档助手在游戏退出后写入。使用前请先备份存档。

## 仓库结构

```
src/                  dinput8.dll 的 C++ 源码（覆盖菜单、UE3 钩子、存档队列、RPC）
db/                   Python 存档助手 / 存档编解码 / 战士编辑器
tools/                可选的物品图标图集生成器
assets/               只有说明占位文件；不包含从游戏中提取的资源
third_party/          随源码附带的 Dear ImGui 与 MinHook 及其许可证
build_mingw.ps1       已验证的 MinGW-w64 构建脚本
build.bat             调用 build_mingw.ps1 的便捷包装
deploy.ps1            把构建产物和助手脚本复制到你的游戏目录
rpc.sh                可选的本地文件 RPC 客户端（用于自动化）
LICENSE               GPL-3.0（继承自上游）
CREDITS.md            署名与致谢
```

源码树中**不包含**游戏文件、解包出来的物品表/图标、存档、运行日志、含个人 ID 的设置或编译出的二进制文件。

## 从源码构建

已验证工具链：**MinGW-w64**（WinLibs / UCRT POSIX，C++17 的 `g++`）。上游项目使用 MSVC；本分支当前在 MinGW-w64 下构建并运行。上游的 `build.bat` 已替换为调用 PowerShell 脚本的包装器。

1. 安装 MinGW-w64（例如 WinLibs），确保 `g++` / `gcc` 在 `PATH` 中；如果不在，可以显式传入 `bin` 目录：
   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File .\build_mingw.ps1 -MinGW "C:\path\to\mingw64\bin"
   ```
2. 在仓库根目录运行：
   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File .\build_mingw.ps1
   ```
   输出：`build\dinput8.dll`。
3. 依赖已随源码放在 `third_party/`（Dear ImGui 1.91.x、MinHook 1.3.3，详见各自许可证）；构建所需文件无需再初始化子模块。

## 安装

如果 Releases 页面有预编译 DLL 可直接下载，也可以用上面步骤自行构建。

1. **关闭游戏。**
2. 先备份你的 `Savedata` 文件夹。
3. 把 `dinput8.dll` 复制到：
   ```
   <你的 LET IT DIE 目录>\Binaries\Win64\dinput8.dll
   ```
4. 把存档助手脚本（`db\lid_save.py`、`db\lid_fighter.py`、`db\lid_apply_queue.py`）复制到：
   ```
   <你的 LET IT DIE 目录>\Binaries\Win64\lid_mod\tools\
   ```
   构建好之后也可以用 `deploy.ps1 -Game "<你的 LET IT DIE 目录>"` 自动完成第 3–4 步。
5. 持久化存档修改需要 Python 3。模组会自动在常见 Python 安装位置查找 `pythonw.exe`；如果找不到，请在首次启动后修改 `Binaries\Win64\lid_mod\settings.ini` 里的 `[save_helper] python=` 为你的 `pythonw.exe` 路径。
6. 启动离线版游戏，按 **Insert**。

### 可选物品目录（物品页）

物品表和图标图集是从游戏内容派生的，**不会随本项目分发**。请针对自己的游戏安装本地生成：

1. 按 `assets/README.txt` 的说明从自己的游戏导出 `UI_Icon_PT_*` 贴图（如果只需要作弊/蘑菇/贴饰/战士页，可以跳过此步）。
2. 运行：
   ```powershell
   python -I tools\build_item_index.py --game "<你的 LET IT DIE 目录>" --icons "<你的图标目录>"
   ```
   它会写出 `assets\items.tsv`、`assets\icons_atlas.png` 和 `assets\README.txt`。
3. 把生成的 `items.tsv` 和 `icons_atlas.png` 复制到 `Binaries\Win64\lid_mod\`。

## 使用注意与安全

- **使用任何存档编辑功能前请备份 `Savedata\`。** 助手会自行在存档旁生成带时间戳的备份并原子写入，但你也应该保留自己的备份。
- 游戏更新或工具链不稳定都可能导致钩子失效/崩溃；若覆盖菜单导致游戏崩溃，删除 `Binaries\Win64\dinput8.dll` 即可恢复原版启动路径。
- 运行时额外贴饰故意不写入存档；不要期待关闭游戏后仍然保留，也不会出现在游戏原生的贴饰格中。
- 仅限离线使用，不要在多人游戏或会影响其他玩家的方式下使用。

## 配置

首次启动时，模组会在 `Binaries\Win64\lid_mod\settings.ini` 创建当前选项配置（旧开发版的调试/诊断日志在本发布版中已关闭）。请不要公开分享你的 `lid_mod` 运行目录：其中可能包含游戏/账号相关的运行数据，例如你生成的贴饰列表和助手日志。仓库的 `.gitignore` 已排除运行日志、设置、存档、生成的资源和构建产物。

## 隐私

本仓库只包含源码和文档，刻意不包含：

- 存档、Steam ID、账号名、个人路径或机器名；
- 玩家机器上的运行日志或 `settings.ini`；
- 提取出的游戏美术资源、物品表或其他专有游戏内容；
- 源码树中的编译 DLL（请使用 Releases 或自行构建）。

## 许可证与致谢

- 本分支和上游项目均使用 **GNU GPL-3.0**，见 [LICENSE](LICENSE)。
- 原始项目：[allenmonkey970/Let_it_die_cheat_menu](https://github.com/allenmonkey970/Let_it_die_cheat_menu)，作者 **allenmonkey970** —— 感谢原作者创作并开源这个模组。
- [Dear ImGui](https://github.com/ocornut/imgui)（MIT）和 [MinHook](https://github.com/TsudaKageyu/minhook)（BSD-2-Clause）已随源码附带，许可证位于 `third_party/`。
- LET IT DIE 是其各自权利人的商标（GungHo Online Entertainment / Grasshopper Manufacture 及关联公司）。本项目是非官方的，与游戏厂商或原作者均无隶属或背书关系。

更完整的署名说明见 [CREDITS.md](CREDITS.md)。
