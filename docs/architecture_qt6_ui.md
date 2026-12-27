# MyMedia Qt6/QML 界面与 M3 音频后端解耦架构设计与实现计划

> 状态：已完成并验收（Qt 最低版本 6.9）  
> 前置基线：[architecture_m1.md](architecture_m1.md)、[architecture_m2.md](architecture_m2.md)、[roadmap.md](roadmap.md)、[AGENTS.md](../AGENTS.md)  
> 视觉参考：`D:\learnspace\git\xmediaplayer`（深色 + 灰色简约风格）  
> 适用范围：`libs/engine`、`libs/backends/audio_sdl`、`apps/player_qt6`、`tests/` 及构建/部署配置

---

## 1. 目标与范围边界

### 1.1 本阶段目标
在 M2 完整单路点播引擎（状态机、暂停/恢复、两阶段 Seek 屏障、`EndOfFile` 保活、`IPlayerObserver`）基础上，提前落地现代化的 **Qt6/QML 桌面播放器前端**，并顺手完成 **M3 音频后端解耦** 与原型清理：
1. **完成 M3 音频后端抽离**：将 `SdlAudioOutput` 提炼至独立分层库 `libs/backends/audio_sdl`（目标 `mymedia::audio_sdl`，支持 DLL / Static 双模式），并在 `IAudioOutput` 与 `SdlAudioOutput` 补齐音量与静音控制。
2. **清理原型壳**：移除 `apps/player_sdl`、`tests/apps/player_sdl` 与 `MYMEDIA_BUILD_SDL_PLAYER`，全面以 `apps/player_qt6` 作为播放器主应用及交互验证载体。
3. **落地 Qt6 RHI 视频渲染底座**：采用 `QQuickRhiItem` + `Qt6::ShaderTools`（`YUV420P` / `NV12` GPU Shader，默认 Direct3D 11 并支持 `--rhi opengl`），为未来 M4 D3D11VA 硬解零拷贝铺平路径。
4. **落地深灰简约现代 Qt6 QML 界面**：参考 IINA 的悬浮控制栏体验实现深色简约界面（无边框自绘标题栏、8 方向缩放、全屏底栏自动隐藏、暂停波纹 HUD、纯音频频谱卡片、OSD 指标浮层、右键菜单、右侧滑出播放列表抽屉），并以异步 Loader 加载工具、快捷键和舞台菜单三个弹窗，同时全面按 **现代 Qt 6 QML 工程规范** 模块化重构（`pragma ComponentBehavior: Bound`、零非限定查找、`qt_add_qml_module`、Design Tokens、GPU 加速动效、`qmllint` 洁净）。
5. **精简实用版能力闭环**：完整接入 M2 引擎能力，并补齐纯前端常用体验（本地播放列表、3 态循环、拖拽中 `KeyFrame` 预览 + 松手 `Accurate` 落点、音量/静音、中英一键实时切换、轻量 JSON 持久化、单/多文件拖拽打开、CLI 自动化验证参数）；**不提前堆砌未实现的 M4–M7 占位入口**（多宫格、在线搜索、录制、字幕、倍速）。

### 1.2 不可违背的工程红线
- **单向无环依赖**：
  - `apps/player_qt6` → `mymedia::engine`、`mymedia::audio_sdl`、`mymedia::base`、`Qt6::*`（含 `Qt6GuiPrivate`）
  - `libs/backends/audio_sdl` → `mymedia::engine`、`mymedia::base`、`SDL2::SDL2`
  - **`apps/player_qt6`、`libs/backends/audio_sdl`、`libs/engine/include/`、`libs/base` 严格零 FFmpeg 依赖。**
- **C++17 与 `AGENTS.md` 硬性约束**：
  - 代码与 QML 中 **严禁出现中文字符**（仅注释可用中文），所有界面文本均使用英文 `qsTr()` 经多语言模块映射；
  - **严禁裸 `new`/`delete`**：Qt 渲染器工厂返回使用 `std::make_unique<T>(...).release()` 交接所有权，RHI 资源全部使用 `std::unique_ptr<QRhi*>` 托管；
  - 头文件保护统一 `#ifndef MYMEDIA_<MODULE>_<FILENAME>_H`；类成员 `m_` 前缀，公开纯 DTO 无前缀；显式类型、`{}` 初始化、`constexpr kPascalCase` 具名常量；`.clang-format` 校验通过。
- **现代 Qt 6 QML 工程规范**：
  - 所有 QML 文件顶部声明 `pragma ComponentBehavior: Bound`；
  - 禁止隐式上下文查找（不使用 legacy `setContextProperty`），通过 `qt_add_qml_module` + `QQmlApplicationEngine::setInitialProperties` + `required property` 显式依赖注入；
  - JS 函数强类型参数与返回值，复杂逻辑全部下沉 C++；
  - 交互优先使用 `TapHandler` / `HoverHandler` / `DragHandler` / `WheelHandler`；
  - `RowLayout`/`ColumnLayout`/`GridLayout` 子项严禁混用 `anchors`；
  - 所有间距/圆角/字号对齐 4px/8px 网格，严禁硬编码色值与魔法数字，全部引用 `Theme` Singleton（Design Tokens）并遵循同心圆角；
  - 列表使用 `ListView` + `QAbstractListModel` + `reuseItems: true` + `Flickable.StopAtBounds` + 独立 `ScrollBar`；
  - 重型弹窗按需 `Loader { asynchronous: true }` 加载并使用 `FocusScope` 管理焦点、`Esc` 关闭、`Tab` 导航；`QtQuick.Effects` 提供 `RectangularShadow` 阴影效果；
  - 动效仅驱动 GPU 属性（`opacity`、`scale`、`x`/`y`、`rotation`、`Translate`/`Scale`），不在 Layout 中高频动画 `width`/`height`；
  - 所有数据/时间/OSD 数字启用等宽数字 `font.features: ({ "tnum": 1 })`；
  - 所有异步/媒体视图补全 Empty / Loading / Playing / Error（带重试入口）四态。

---

## 2. 核心架构决策记录（ADR）

| 编号 | 决策主题 | 拍板方案 | 说明与演进衔接 |
| :--- | :--- | :--- | :--- |
| **ADR-1** | 音频后端解耦与原型清理 | 抽离 `libs/backends/audio_sdl`（`mymedia::audio_sdl`），彻底移除 `apps/player_sdl` | 提前闭环 M3；DLL / Static 双模式均由根 `libs/CMakeLists.txt` 的 `mymedia_library(audio_sdl ...)` 统一管理。 |
| **ADR-2** | 音量与静音契约 | 在 `IAudioOutput` 与 `SdlAudioOutput` 新增 `setVolume(float)` / `setMuted(bool)` | 音频回调内原子无锁读取音量/静音；静音时正常消费缓冲并推进音频时钟，杜绝静音导致音画同步停滞。 |
| **ADR-3** | 视频渲染管线 | `QQuickRhiItem` + `YUV420P`/`NV12` GPU Shader（HLSL 50 + GLSL 330/150）；默认 D3D11，支持 `--rhi opengl` | 非 `Yuv420p`/`Nv12` 帧经 `engine::VideoConverter` 转 `Yuv420p` 统一上屏；未来 M4 D3D11VA 硬解可直接在同渲染器内新增 Native Texture 零拷贝分支。 |
| **ADR-4** | QML 依赖注入与类型安全 | `qt_add_qml_module(URI MyMedia.Player)` + `Theme.qml` Singleton + `setInitialProperties` + `required property` | 彻底告别 Qt 5 `setContextProperty`，确保 `pragma ComponentBehavior: Bound` 与 `qmllint` 零警告通过。 |
| **ADR-5** | 进度条拖拽 Seek | 拖拽期间节流（50 ms）发 `SeekMode::KeyFrame`，松手/点选发 `SeekMode::Accurate` | 充分利用 M2 双 Seek 模式与 Latest-wins 合并机制，兼顾拖拽顺滑与落点精确。 |
| **ADR-6** | 播放列表、EOF 与循环 | 3 态循环：`StopAtEnd`（顺序连播，末项保留 M2 EOF 停末帧）/ `LoopPlaylist` / `LoopSingle` | 多文件拖入自动加载至播放列表并播首项；单曲循环直接复用 M2 `EndOfFile` 态下 `resume()` 从头重播契约。 |
| **ADR-7** | 多语言国际化 | Qt6 原生 `qsTr()`（源码全英文）+ `Qt6::LinguistTools` 编译 `player_qt6_zh_CN.ts` → `.qm` + `I18nManager`（`QTranslator` + `retranslate()`） | 严守 `AGENTS.md` 代码零中文约定；首次启动跟随系统语言，支持 UI 一键实时切换中/英无需重启。 |
| **ADR-8** | 配置持久化 | 轻量 JSON 文件持久化（语言、音量、静音、循环模式、窗口尺寸、本地播放列表），支持 `--config-dir` 隔离 | 测试与 CLI 回归通过 `--config-dir` 指向临时目录，绝不污染用户本地配置。 |
| **ADR-9** | 构建与部署 | 默认 `MYMEDIA_BUILD_QT6_PLAYER=ON`，配置 `deploy_qt6_player.cmake` 自动部署独立运行时 | 输出目录自包含 Qt6 DLL/插件/QML/`.qm`、FFmpeg/SDL2/MinGW/mymedia DLL 与 `qt.conf`，双击或命令行即开即用。 |

---

## 3. 系统架构与数据流

```mermaid
flowchart LR
    subgraph QML["apps/player_qt6/qml (Qt 6 QML Module: MyMedia.Player)"]
        THEME["Theme.qml (Singleton Tokens)"]
        MAIN["Main.qml (Window + Shortcuts + Dialogs)"]
        TB["TitleBar.qml"]
        VS["VideoStage.qml (VideoItem + 4 UI States + HUD + OSD)"]
        CB["ControlBar.qml (Slider + Transport + Volume + Loop)"]
        PD["PlaylistDrawer.qml (ListView + PlaylistModel)"]
        POP["Lazy Loaders: ToolsPopup / ShortcutsPopup / StageContextMenu"]
    end

    subgraph QT_CORE["apps/player_qt6 (mymedia_player_qt6_core)"]
        CTRL["PlayerController (QObject)"]
        PLM["PlaylistModel (QAbstractListModel)"]
        CFG["AppConfigStore (JSON)"]
        I18N["I18nManager (QTranslator + retranslate)"]
        CLI["CliOptions / CliRunner"]
        VI["VideoItem (QQuickRhiItem + IVideoSink)"]
        VR["VideoItemRenderer (QRhi + YUV420P/NV12 Shaders)"]
    end

    subgraph ENGINE["libs/engine (mymedia::engine)"]
        PLAYER["Player (M2 状态机 + 两阶段 Seek 屏障)"]
        VCONV["VideoConverter (兜底转 YUV420P)"]
        OBS["IPlayerObserver"]
    end

    subgraph AUDIO["libs/backends/audio_sdl (mymedia::audio_sdl)"]
        SDLA["SdlAudioOutput (IAudioOutput + Volume/Mute)"]
    end

    subgraph BASE["libs/base (mymedia::base)"]
        LOG["Log / Status / BoundedQueue"]
    end

    MAIN --> CTRL
    MAIN --> I18N
    PD --> PLM
    VS --> VI
    CTRL --> PLAYER
    CTRL --> SDLA
    CTRL --> PLM
    CTRL --> CFG
    OBS -. "QueuedConnection" .-> CTRL
    PLAYER -->|"onVideoFrame (VideoPresent 线程)"| VI
    VI -->|"Mailbox + 合并 update()"| VR
    VI -. "非常规格式按需转换" .-> VCONV
    PLAYER --> SDLA
    PLAYER --> LOG
    SDLA --> LOG
```

### 3.1 线程与生命周期红线
1. **引擎回调切线程**：`PlayerController` 内部持有独立 `IPlayerObserver` 适配器；`onEvent()` 严禁在回调线程直接调用 `Player::open()` / `Player::stop()` / `QObject` 非线程安全方法，一律通过 `QMetaObject::invokeMethod(..., Qt::QueuedConnection)` 投递至 GUI 线程处理。
2. **视频帧单帧邮箱（Zero-Blocking）**：`VideoItem::onVideoFrame(VideoFrame)` 仅在极短锁内覆盖单槽 `m_pendingFrame` 并原子置位 `m_updateScheduled`，通过合并后的 `Qt::QueuedConnection` 在 GUI 线程调 `update()`；渲染线程在 `synchronize()` 取帧并在 `render()` 上传 `QRhiTexture` 绘制，绝不阻塞 `VideoPresent` 线程。
3. **安全停机顺序**：窗口关闭或 `PlayerController::shutdown()` 时，必须先 `Player::stop()` 回收所有引擎线程、再解绑 `VideoItem` 与关闭 `SdlAudioOutput`，最后保存 JSON 配置并销毁 `QQmlApplicationEngine`。

---

## 4. 模块与目录规划

### 4.1 后端抽离：`libs/backends/audio_sdl/`
```text
libs/backends/
├── CMakeLists.txt
└── audio_sdl/
    ├── CMakeLists.txt
    ├── include/mymedia/audio_sdl/
    │   └── sdl_audio_output.h      # 导出 MYMEDIA_AUDIO_SDL_API，含 setVolume / setMuted
    └── src/
        └── sdl_audio_output.cpp
```
- `IAudioOutput`（`libs/engine/include/mymedia/engine/interfaces.h`）新增两个虚接口：
  - `virtual void setVolume(float volume) = 0;`（取值范围 `[0.0f, 1.0f]`，实现方负责 clamp）
  - `virtual void setMuted(bool muted) = 0;`
- `SdlAudioOutput` 内部使用 `std::atomic<float> m_volume{1.0f}` 与 `std::atomic<bool> m_muted{false}`；在 `fill()` 拷贝完 PCM 字节后：
  - 若 `muted || volume <= 0.0f`，清零输出缓冲（`m_playedBytes` 与时钟上报仍按正常消费推进）；
  - 若 `volume < 1.0f`，对 `int16_t` 采样原地线性缩放并 clamp 至 `[-32768, 32767]`；
  - 若 `volume >= 1.0f`，零额外开销直接透传。

### 4.2 Qt6 播放器：`apps/player_qt6/`
```text
apps/player_qt6/
├── CMakeLists.txt                  # mymedia_player_qt6_core + mymedia_player_qt6 + qt_add_qml_module + qt6_add_shaders + qt6_add_translation
├── deploy_qt6_player.cmake         # Windows 独立运行时部署（Qt6/QML/plugins/.qm/FFmpeg/SDL2/MinGW/mymedia/qt.conf）
├── main.cpp                        # CLI 解析、日志初始化、RHI 选择、SDL_Init(AUDIO)、QML 装配与事件循环
├── app_config_store.h/.cpp         # JSON 持久化（语言、音量、静音、循环模式、窗口宽高、播放列表）
├── cli_options.h/.cpp              # 命令行参数解析与 usage 文案
├── i18n_manager.h/.cpp             # 多语言管理（系统语言检测、QTranslator 加载/切换、QQmlEngine::retranslate()）
├── playlist_model.h/.cpp           # QAbstractListModel（文件项增删清、当前索引、标题/路径/存在性角色）
├── player_controller.h/.cpp        # QML 门面（Player 生命周期、拖拽 Seek 节流、3 态循环、EOF 推进、OSD 统计汇总）
├── video_geometry.h/.cpp           # 纯 C++ 可单测工具：YUV 色域矩阵生成（BT.709/BT.601）、NDC Letterbox 矩形计算
├── video_item.h/.cpp               # QQuickRhiItem + IVideoSink + VideoItemRenderer（YUV420P/NV12 GPU Shader + 兜底转换）
├── shaders/
│   ├── video.vert                  # 顶点着色器（NDC Letterbox 缩放与偏移）
│   ├── yuv420p.frag                # 3 平面 Y/U/V → RGB 片段着色器
│   └── nv12.frag                   # 2 平面 Y/UV → RGB 片段着色器
├── translations/
│   └── player_qt6_zh_CN.ts         # 简体中文翻译源文件（构建期编译为 .qm）
├── resources/imgs/                 # 复用 xmediaplayer 极简线性 SVG（约 20 个）+ 定制 MyMedia emblem.svg
└── qml/
    ├── Theme.qml                   # pragma Singleton Design Tokens（深灰配色、4/8px 间距、同心圆角、字号、动效时长）
    ├── Main.qml                    # 无边框顶层 Window、快捷键、FileDialog、各模块装配
    ├── TitleBar.qml                # 38px 自绘标题栏（DragHandler 拖动、徽标、当前标题、打开/更多/置顶/最小化/最大化/关闭）
    ├── VideoStage.qml              # VideoItem + Empty/Opening/AudioOnly/Error(含重试) 四态 + PauseHudBadge + OsdPanel + DropArea
    ├── ControlBar.qml              # 68px 底栏（全屏自动隐藏、进度条+悬浮时间气泡、播停/上下曲/时间、音量/静音/3态循环/列表/全屏）
    ├── PlaylistDrawer.qml          # 340px 右侧滑出抽屉（Translate GPU 动画、ListView reuseItems、StopAtBounds + 独立 ScrollBar）
    ├── ToolsPopup.qml              # Lazy Loader 加载：OSD 开关、语言切换（EN / 中文）、快捷键入口（FocusScope）
    ├── ShortcutsPopup.qml          # Lazy Loader 加载：快捷键速查弹窗（FocusScope + Esc 关闭）
    ├── StageContextMenu.qml        # 舞台右键菜单（打开、播放/暂停、停止、循环、静音、全屏、播放列表、OSD、快捷键）
    ├── ResizeHandles.qml           # 非最大化/非全屏时的 8 方向窗口缩放热区
    └── components/
        ├── CinemaButton.qml        # 统一深灰/银白高亮/幽灵/危险按钮（TapHandler/AbstractButton + Tokens）
        ├── CinemaSlider.qml        # 极简细轨进度/音量滑块
        ├── CinemaTextField.qml     # 等宽输入框
        ├── CinemaMenuItem.qml      # 带图标、选中态、快捷键提示的菜单项
        ├── CinemaMenuSeparator.qml # 菜单分割线
        ├── PauseHudBadge.qml       # GPU 动画暂停/播放波纹提示（SVG + opacity/scale/rotation，不用 Canvas）
        ├── WelcomeCard.qml         # 空态欢迎卡（拖拽提示 + 打开本地文件主按钮）
        ├── AudioCard.qml           # 纯音频播放卡片（9 根 Scale yScale GPU 频谱条动画）
        └── OsdPanel.qml            # 右上角半透明等宽指标面板（解码/呈现/丢帧、分辨率、码流编解码器、时钟、Epoch、RHI）
```

### 4.3 设计令牌规范（`Theme.qml`）
严格对齐 `xmediaplayer` 深灰配色与 4px/8px 网格，严禁在业务 QML 中出现裸十六进制色值与魔法数字：
- **色彩令牌**：`canvas (#111113)`、`surface (#1A1A1E)`、`overlay (#EB1A1A1E)`、`control (#222227)`、`hover (#2A2A30)`、`pressed (#161619)`、`line (#27272A)`、`lineHover (#3F3F46)`、`focusLine (#71717A)`、`primary (#F4F4F5)`、`secondary (#A1A1AA)`、`muted (#71717A)`、`silver (#E4E4E7)`、`silverPressed (#D4D4D8)`、`danger (#EF4444)`、`dangerBorder (#B91C1C)`、`dangerText (#FCA5A5)`、`activeSurface (#29292E)`、`scrim (#80111113)`、`hudBackground (#9E141417)`、`hudBorder (#55F4F4F5)`。
- **间距与尺寸令牌**：`space1 (4)`、`space2 (8)`、`space3 (12)`、`space4 (16)`、`space6 (24)`；`titleBarHeight (38)`、`controlBarHeight (68)`、`drawerWidth (340)`、`controlHeight (30)`。
- **同心圆角令牌**：`radiusSm (4)`、`radiusMd (6)`、`radiusLg (8)`、`radiusXl (12)`、`radiusCard (14)`（如外容器 `radiusXl = 12`、内边距 `4` 时，内部子控件严格取 `radiusLg = 8`）。
- **动效与字体令牌**：`animFastMs (120)`、`animNormalMs (200)`、`animSlowMs (360)`、`hideControlsDelayMs (2500)`；`fontUi ("Microsoft YaHei UI")`、`fontMono ("Cascadia Mono")`。

### 4.4 测试目录变更（遵循 `AGENTS.md` 镜像约定）
```text
tests/
├── libs/backends/audio_sdl/
│   └── case_sdl_audio_output.cpp       # 从 tests/apps/player_sdl 迁移 + 新增音量缩放与静音时钟推进单测
└── apps/player_qt6/
    ├── case_cli_options.cpp            # 命令行参数解析、合法/非法参数、默认值测试
    ├── case_app_config_store.cpp       # JSON 持久化读写、损坏/缺失兜底、目录隔离测试
    ├── case_i18n_manager.cpp           # 系统语言映射、中英实时切换、翻译加载验证
    ├── case_playlist_model.cpp         # 列表增删清、越界保护、多文件导入、角色数据验证
    ├── case_video_geometry.cpp         # BT.709/BT.601 矩阵系数、Letterbox 宽高比与边界值测试
    └── case_player_controller.cpp      # 状态流转、3 态循环/EOF 行为、Seek 节流与音量持久化测试（使用真实/哑音频驱动）
```
- 同步移除 `tests/apps/player_sdl/`，并更新 `tests/cases_config.txt`、`tests/CMakeLists.txt` 及 `tests/integration/case_player_control.cpp` 的头文件包含路径（`<mymedia/audio_sdl/sdl_audio_output.h>`）。

---

## 5. 分步实施与验收计划

本计划拆分为 **6 个独立可验证阶段**，每阶段完成后均需通过构建检查（DLL + Static 双预设）、对应单元测试与格式/静态检查，再进入下一阶段：

| 阶段 | 核心内容 | 产出文件与改动 | 验收标准 |
| :---: | :--- | :--- | :--- |
| **Step 1** | **M3 音频后端抽离与音量/静音** | 升级 `IAudioOutput`；新增 `libs/backends/audio_sdl`（DLL/Static 导出 + 回调音量/静音）；更新 `libs/CMakeLists.txt` 与 `integration/case_player_control.cpp` | `SdlAudioOutputTest.*`（含新增音量缩放与静音时钟推进用例）及既有 `Player*` 集成测试在 DLL + Static 双预设下全部通过 |
| **Step 2** | **清理 `player_sdl` 与升级根构建** | 删除 `apps/player_sdl/` 与 `tests/apps/player_sdl/`；更新根 `CMakeLists.txt`、`CMakePresets.json`、`tests/CMakeLists.txt`、`tests/cases_config.txt`（默认开启 `MYMEDIA_BUILD_QT6_PLAYER=ON`，配置 Qt6 组件：`Core Gui Qml Quick QuickControls2 QuickDialogs2 QuickLayouts ShaderTools LinguistTools Svg`） | 无 `player_sdl` 残留引用；现有 `mymedia_tests` 全量通过 |
| **Step 3** | **Qt6 核心 C++ 层与 RHI 渲染管线** | 实现 `cli_options`、`app_config_store`、`i18n_manager`、`playlist_model`、`video_geometry`、`video_item`（`QQuickRhiItem` + `video.vert`/`yuv420p.frag`/`nv12.frag`）、`player_controller`、`main.cpp` 及 `deploy_qt6_player.cmake` | `mymedia_player_qt6_core` 与 Shader 编译通过；零裸 `new`/`delete`、零 FFmpeg 依赖、零代码中文 |
| **Step 4** | **模块化 Qt6 QML 界面、SVG 与多语言** | 落地 `Theme.qml`、`components/*`、`TitleBar`、`VideoStage`、`ControlBar`、`PlaylistDrawer`、`ToolsPopup`、`ShortcutsPopup`、`StageContextMenu`、`ResizeHandles`、`Main.qml`、SVG 图标集与 `translations/player_qt6_zh_CN.ts` | `qmllint` 零警告/零错误通过；`.qm` 翻译生成正常；所有 QML 文件满足 `pragma ComponentBehavior: Bound`、无非限定查找、Layout/Anchors 纪律、GPU 动画与四态完整性 |
| **Step 5** | **Qt6 单元测试与部署闭环** | 新增 `tests/apps/player_qt6/case_*.cpp` 接入统一 `mymedia_tests`；补齐 CTest 运行时环境变量（含 Qt6 DLL 与 `QT_QPA_PLATFORM=offscreen` 支持）；验证独立部署目录 `mymedia_player_qt6.exe` | DLL + Static 双预设构建通过；`ctest` 全量回归 100% 通过 |
| **Step 6** | **实机/自动化冒烟验收与收口** | 使用 `ffmpeg` 合成音视频/纯音频样片实测 `mymedia_player_qt6`（D3D11 与 `--rhi opengl`、`--auto-exit`、`--max-duration-ms`、`--lang zh/en`、`--osd`、`--config-dir`）；全量 `.clang-format` 校验；核对 `docs/roadmap.md` 与文档一致性 | 启动渲染无报错、音画正常播放/暂停/Seek/EOF/循环、中英实时切换生效、无内存与线程泄漏、工作区整洁 |

