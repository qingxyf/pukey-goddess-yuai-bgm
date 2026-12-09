# 高醉酒值自动播放雨爱（《酒鬼女神的酒诡》BGM Mod）

适用于 Steam 游戏 **《酒鬼女神的酒诡 / PUKEY GODDESS SHOT TRICK》**（UE 5.8 CL-58902052）的轻量级原生 Mod。

当玩家快喝吐（**剩余耐受度处于 `1% < X < 30%`**，即已醉 70%~99% 但尚未爆表）时，自动平滑淡出原游戏 BGM，并渐入循环播放内嵌的《雨爱》BGM（默认已降 5 dB）；当状态恢复、喝吐死亡、进入探索模式、退回主菜单或退出游戏时，平滑渐出停止并恢复原游戏 BGM。

---

## 下载使用

可直接前往右侧 **[Releases](../../releases/latest)** 下载打包好的 `酒鬼女神的酒诡_yuai残血BGM_Mod.zip`（或直接从仓库的 [`release/`](release/) 目录下载）。

### 安装步骤
1. 在 Steam 游戏库右键 **《酒鬼女神的酒诡》** → **管理** → **浏览本地文件**。
2. 依次打开目录：`PUKEY_GODDESS_SHOT_TRICK\Binaries\Win64\`（能看到 `PUKEY_GODDESS_SHOT_TRICK-Win64-Shipping.exe`）。
3. 按需复制文件到该目录：
   - **没有安装其他 Mod**：将 `version.dll` 和 `yuai.asi` 一起放入 `Binaries\Win64\`。
   - **已安装 Ultimate ASI Loader 等通用加载器**：只需放入 `yuai.asi`（放 `Binaries\Win64\` 或 `Binaries\Win64\plugins\` 均可），无需覆盖原有加载器。
   - **已安装其他占用了 `version.dll` 的 Mod**：把原来的 `version.dll` 改名为 `version_chain.dll`，再放入本项目的 `version.dll` 与 `yuai.asi`，即可链式共存。
4. 正常从 Steam 启动游戏即可生效（仅依赖 Windows 系统自带的 `KERNEL32.dll`，无需安装任何运行库）。

### 卸载方法（对游戏本体零影响）
游戏本体原目录中不包含这两个文件，本 Mod 也不会修改任何游戏原文件或存档：
- 仅禁用本 Mod：删除 `yuai.asi` 即可。
- 彻底卸载：删除 `Binaries\Win64\` 下的 `yuai.asi` 和 `version.dll` 即可，游戏会自动恢复加载系统自带的 `version.dll`。

---

## 文件说明

| 文件 | 说明 |
| :--- | :--- |
| `yuai.asi` | Mod 核心本体（内嵌降 5 dB 处理的音频资源，无需外部音频文件；仅监控玩家本人 `ABCS_Drinker_Player`） |
| `version.dll` | 极简通用 ASI 加载器：自动加载同目录与 `plugins\` 下的所有 `*.asi`，并支持 `version_chain.dll` 链式加载 |

---

## 可选自定义配置

不放配置文件时即使用内置音乐和默认参数（`-5 dB`、`1% < X < 30%`、`1.5s` 渐入渐出）。  
如需换歌或微调参数，在 `Binaries\Win64\` 下新建 `yuai.ini`：

```ini
[General]
; 可选外部音频文件（支持 mp3 / wav / ogg / flac），不放该文件则使用内置音乐
MusicFile=custom_bgm.mp3
; 音量（dB），默认 -5.0
VolumeDb=-5.0
; 渐入 / 渐出时长（秒）
FadeInSeconds=1.5
FadeOutSeconds=1.5

[Threshold]
; 剩余耐受度比例 = (AlcoholMax - AlcoholCurrent) / AlcoholMax
; 默认生效范围：1% < X < 30%
MinRemainingPercent=0.01
MaxRemainingPercent=0.30
MinRemainingAbsolute=0

[Behavior]
; 触发时是否平滑关闭原游戏 BGM（1=关闭，0=叠加）
MuteGameBGM=1
; 暂停游戏时是否同步暂停自定义音乐（1=同步暂停，0=继续播放）
SyncGamePause=1
; 是否输出调试日志 yuai_bgm.log（1=开启，0=关闭）
EnableLog=0
```

---

## 从源码构建

需要 Windows x64 MSVC 工具链（Visual Studio Build Tools / Desktop development with C++）：

```bat
build.bat
```

编译产物位于 `build\version.dll` 与 `build\yuai.asi`。

## 第三方依赖
- [MinHook](https://github.com/TsudaKageyu/minhook)（BSD-2-Clause）
- [miniaudio](https://github.com/mackron/miniaudio)（Public Domain / MIT-0）

## 注意事项
- 未签名的代理 DLL 偶尔可能被杀毒软件误报，如被拦截请添加信任。
- 本 Mod 内置函数头校验：若未来游戏版本更新导致内存偏移变化，Mod 会自动安全停用，不会引起游戏崩溃。
