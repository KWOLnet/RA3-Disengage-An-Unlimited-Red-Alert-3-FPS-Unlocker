# RA3 Disengage — An Unlimited Red Alert 3 FPS Unlocker

RA3 Disengage 1.4 是《命令与征服：红色警戒 3》Windows 版的帧率解锁补丁，可选择 60、90、120、144 FPS 或不限制帧率。补丁兼容基于 RA3 1.12 引擎的 MOD，并保留原版 15 Hz 战斗逻辑，让不同渲染帧率的玩家可以彼此联机，也可以与使用原版 30 FPS 客户端的玩家同步对战。

RA3 Disengage 1.4 unlocks the frame rate in Command & Conquer: Red Alert 3 on Windows. Choose 60, 90, 120, 144 FPS or uncapped rendering. The patch supports mods built for RA3 1.12 and preserves the original 15 Hz battle simulation, so players using different render frame rates can stay in sync with each other and with players on the stock 30 FPS client.

## MOD 与联机 / Mods and multiplayer

联机时，所有玩家需使用相同的游戏版本和数据。玩 MOD 时，也要使用相同的 MOD 版本。自带修改版引擎的 MOD 需要保留补丁所用的 1.12 指令布局。

All players in a match need the same game version and data, including the same mod version when playing a mod. Mods that ship a custom executable must retain the 1.12 engine layout used by the patch.

## 使用补丁器

1. 退出游戏，运行 `RA3 Disengage.exe`，选择游戏 `Data` 目录中的 `ra3_1.12.game` 或兼容的 `.game` 文件。
2. 选择最大帧率，点击「应用补丁 (Patch)」。之后照常从原来的启动器启动游戏或 MOD。
3. 要更换帧率，再次选择同一文件和新档位，点击「应用补丁」。要恢复原版，点击「还原原版 (Depatch)」。

## 源码构建

需要 Windows、Python 3.8 或更高版本、Visual Studio 的 x86 C++ 生成工具和 Windows SDK。从仓库根目录运行以下 PowerShell 命令，将第二条命令的路径替换为自己的原版 RA3 1.12 参考文件。

```powershell
.\build.cmd
python .\build_patcher.py "C:\Games\Red Alert 3\Data\ra3_1.12.game"
```

构建完成后，可在仓库根目录找到 `RA3 Disengage.exe`。

## 代码入口

- [frame.cpp](frame.cpp) 实现绘制调度、镜头和模型插值、粒子特效与录像显示。[network_frames.h](network_frames.h) 管理联机等待时的补绘，[target_cursor.inl](target_cursor.inl) 处理地面瞄准标记。
- [patcher.cpp](patcher.cpp) 实现图形界面、应用与还原。[game_image.h](game_image.h) 处理 PE 映像，[build_patcher.py](build_patcher.py) 定义 1.12 的补丁位置并封装安装程序。`ra3-layout-1.1.bin` 用于识别和还原旧版补丁。
- [install.py](install.py) 提供可选的并排安装方式。构建补丁器后，运行 `python install.py "游戏根目录"`，可通过 `RA3-Uncapped.cmd` 启动单独的高帧率副本。

Powered by KWonline · Made by Win! / Hardbass

## 贡献者 / Contributors

Win! · Hardbass · Codex
