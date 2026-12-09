# 高醉酒值自动播放雨爱（《酒鬼女神的酒诡》三段式自定义 BGM + 游戏内声音设置 UI Mod）

适用于 Steam 游戏 **《酒鬼女神的酒诡 / PUKEY GODDESS SHOT TRICK》**（UE 5.8 CL-58902052）的轻量级原生 Mod。

### v2.0 核心特性
- **三档耐受度自动切换 + 无缝交叉淡入淡出**（均自动去除曲首空白，默认 **-5 dB**，自动联动游戏「总音量 / 背景音乐」滑块）：
  1. **满血（默认阈值 `100%`）**：`朋友的酒 DJ`
  2. **半血（默认阈值 `50%`）**：`AIZO`（自动跳过 750ms 曲首空白）
  3. **残血（默认阈值 `30%`）**：`雨爱`
- **游戏内「声音设置」界面直接可视化配置**（使用游戏内置 **MiSans-Demibold** 字体，原生暗黑品红风格）：
  - **歌曲名**：左键点击弹出文件选择器，可自由替换为电脑里任意 `.mp3` / `.wav` / `.ogg` / `.flac`（同样自动跳过开头空白）；右键点击恢复内置歌曲。
  - **播放阈值**：滑块 / 左右箭头自由调节（`5%` ~ `100%`）。
  - **歌曲强度**：滑块 / 左右箭头自由调节（`-24 dB` ~ `+6 dB`，默认 `-5 dB`）。
  - **是否播放**：小喇叭图标，点击切换为带斜线静音状态；关闭某档时该档会自动回落播放游戏原 BGM。
  - 联动游戏原生 **「默认」**（一键恢复默认三首歌与参数）和 **「确定」** 按钮，自动保存至 `yuai.ini`。
- **安全停止**：剩余耐受度 `<= 1%`、喝吐死亡、进入探索模式、退回主菜单或退出游戏时自动平滑渐出停止并恢复原游戏 BGM；暂停游戏时同步暂停音乐。

---

## 下载与安装

前往右侧 **[Releases](../../releases/latest)** 下载 `酒鬼女神的酒诡_yuai三段BGM_Mod.zip`（或直接从仓库 [`release/`](release/) 目录获取）。

1. Steam 库右键 **《酒鬼女神的酒诡》** → **管理** → **浏览本地文件**。
2. 进入 `PUKEY_GODDESS_SHOT_TRICK\Binaries\Win64\`（能看到 `PUKEY_GODDESS_SHOT_TRICK-Win64-Shipping.exe`）。
3. 复制文件到该目录：
   - **未安装其他 Mod**：将 `version.dll` 和 `yuai.asi` 一起放入 `Binaries\Win64\`。
   - **已安装 Ultimate ASI Loader 等通用加载器**：只需放入 `yuai.asi`（放 `Binaries\Win64\` 或 `Binaries\Win64\plugins\` 均可），零冲突。
   - **已安装其他占用了 `version.dll` 的 Mod**：把原来的 `version.dll` 改名为 `version_chain.dll`，再放入本项目的 `version.dll` 和 `yuai.asi` 即可链式共存。
4. 正常从 Steam 启动游戏，打开 **设置 → 声音设置** 即可看到新增的三行配置项。

### 卸载方法（对游戏本体零影响）
游戏本体原目录中不含这两个文件，且本 Mod 不修改任何游戏原文件或存档：
- 仅禁用本 Mod：删掉 `yuai.asi`（及可选 `yuai.ini`）。
- 彻底卸载：删掉 `Binaries\Win64\` 下的 `yuai.asi` 与 `version.dll` 即可。

---

## 从源码构建

需要 Windows x64 MSVC 工具链（Visual Studio Build Tools / Desktop development with C++）：

```bat
build.bat
```

编译产物位于 `build\version.dll` 与 `build\yuai.asi`。

## 第三方依赖
- [Dear ImGui](https://github.com/ocornut/imgui)（MIT）
- [MinHook](https://github.com/TsudaKageyu/minhook)（BSD-2-Clause）
- [miniaudio](https://github.com/mackron/miniaudio)（Public Domain / MIT-0）

## 注意事项
- 未签名的代理 DLL 偶尔可能被杀毒软件误报，如被拦截请添加信任。
- 本 Mod 内置函数头校验：若未来游戏版本更新导致内存偏移变化，Mod 会自动安全停用，不会导致游戏闪退。
