# MyMedia Qt6/QML 异步高并发与多路播放界面接入方案设计

> **已归档**　本文保留早期 Qt6 多路播放界面的设计背景。当前并发模型和分阶段实施计划请参阅 [并发、渲染与控制面重构架构设计](architecture_concurrency_refactor.md)。
>
> 前置基线：[architecture_high_concurrency.md](architecture_high_concurrency.md)、[architecture_qt6_ui.md](architecture_qt6_ui.md)、[AGENTS.md](../AGENTS.md)  
> 交互参考：`D:\learnspace\git\xmediaplayer\apps\player_qt6`  
> 适用范围：`libs/engine`、`apps/player_qt6`、`tests/` 及构建/部署配置

---

## 1. 目标与范围边界

### 1.1 本阶段目标
将已合并到 `main` 的高并发多路调度引擎（`EngineRuntime`、`PlaybackSession`、`AudioRouter`、`SourceManager`、`LiveStreamHub`、`ProtocolSourceFactory`）完整接入 `apps/player_qt6` 桌面界面，使用户可以直接在界面上流畅体验并压测以下能力：

1. **统一单/多路底层架构**：彻底消除现有 `PlayerController`（旧单路 `Player` + 独立 `SdlAudioOutput`）与骨架 `MultiPaneController`（`EngineRuntime` + `SdlAudioDevice`）的双轨分裂与音频设备竞争，将 **1 画面视为 1 路多画面特例**，由单一 `MultiPaneController` 统一驱动 1 / 4 / 9 / 16 / 32 / 64 路播放。
2. **异步非阻塞打开与双协议后端对照**：
   - 接入自研 Boost.Asio 无阻塞协议栈（`mymedia::protocol::ProtocolSourceFactory`，支持 `rtmp://`、`rtsp://`、`http://` FLV 及本地文件回退），并利用 `SourceManager` 自动实现同 URL 单飞合并与 `LiveStreamHub` 扇出复用。
   - 新增可安全取消的 FFmpeg 网络流源工厂，支持界面一键切换 **Protocol（自研异步） / FFmpeg（直拉对照）** 两种后端，并隔离各自的 `SourceManager`。
   - 通过有界后台线程池异步打开本地与网络流，配合窗格加载遮罩与取消按钮，确保 64 路并发拉起时不阻塞 UI 线程。
3. **极简美学与深度测试并重**：
   - 保留 `mymedia` 现有模块化暗色极简风格（极简标题栏 + 极简画布：仅焦点边框与必要中央状态反馈）。
   - 采用**混合控制容器**：高频控制（布局、打开流、混音、后端、OSD）收纳进 `ToolsPopup`；深度并发压测控制（一键填满当前网格、全播/全暂停/全停/清理隐藏窗格/全关、焦点音频路由、硬解偏好与降级策略）收纳进**独立非模态浮动控制台**。
4. **全链路可观测性与 CLI 快捷压测**：
   - 升级右上角 `OsdPanel` 为**两段式实时并发监控面板**（全局引擎/音频/内存/`SourceManager` 统计 + 当前焦点窗格详情）。
   - 扩展 CLI 压测参数（`--layout`、`--mix-all`、`--fill-all`、`--stream-backend`、多位置参数），支持一键命令行拉起多路压测。

### 1.2 明确的非目标（Out of Scope）
- 本期**不接入直播直录（`StreamRecorder`）界面入口**（录制弹窗、路径选择与录制状态条留待后续迭代）。
- 本期**不引入字幕、在线搜索服务、收藏夹、倍速播放**等功能。
- 本期**不改动 `Demuxer::open(url)` 默认的本地文件白名单行为**（`protocol_whitelist="file"` 保持原样，不破坏现有单测与安全基线）。

### 1.3 不可违背的工程红线
- **依赖边界**：
  - `apps/player_qt6` → `mymedia::engine`、`mymedia::protocol`、`mymedia::audio_sdl`、`mymedia::base`、`Qt6::*`、`SDL2::SDL2`。
  - `apps/player_qt6` 与 `libs/engine/include/` 继续保持**零 FFmpeg 头文件依赖**。
- **C++17 与 `AGENTS.md` 规范**：
  - 源码与 QML 字符串**禁止硬编码中文**（仅注释可用中文），所有 UI 文本通过英文 `qsTr()` + `translations/player_qt6_zh_CN.ts` 映射；
  - 禁止裸 `new`/`delete`，智能指针托管全部资源；
  - 头文件保护统一 `#ifndef MYMEDIA_<MODULE>_<FILENAME>_H`；类成员 `m_` 前缀，纯 DTO 无前缀；显式类型、`{}` 初始化、`constexpr kPascalCase` 具名常量。
- **现代 Qt 6 QML 规范**：
  - 全部 QML 顶部声明 `pragma ComponentBehavior: Bound`，通过 `setInitialProperties` + `required property` 注入，不使用 `setContextProperty`；
  - 所有尺寸/间距/圆角/颜色引用 `Theme` Singleton，数字启用 `font.features: ({ "tnum": 1 })`；
  - 弹窗与独立浮动控制台使用 `Loader { asynchronous: true }` 按需加载。

---

## 2. 核心架构决策记录（ADR）

| 编号 | 决策主题 | 拍板方案 | 理由与收益 |
| :--- | :--- | :--- | :--- |
| **ADR-1** | 控制器收口 | 保留 `MultiPaneController` 作为唯一统一控制器，合入原 `PlayerController` 能力并移除旧 `PlayerController` | 消除双套引擎与双套 SDL 音频设备抢占；1 画面与多画面共用一套 `EngineRuntime` + `AudioRouter` + `VsyncScheduler` 代码路径。 |
| **ADR-2** | 窗格模型暴露 | 新增 `PaneObject`（每窗格轻量 `QObject`），`MultiPaneController` 提供 `pane(index)`、`focusedPaneObject` 及焦点快捷属性 | 避免单控制器属性爆炸，同时 `ControlBar` / `PlaylistDrawer` / `StageContextMenu` 可无痛绑定当前焦点窗格。 |
| **ADR-3** | 双拉流后端与隔离 | `libs/engine` 新增支持安全网络白名单与 `AVIOInterruptCB` 的 `createFfmpegStreamSourceFactory()`；UI 侧为 `Protocol` 与 `FFmpeg` 各持一个独立 `SourceManager` | 不破坏 `Demuxer::open` 本地文件安全默认值；严格隔离两套后端的 `LiveStreamHub`，避免同一 URL 在切换后端后错误复用旧连接。 |
| **ADR-4** | 异步打开与防乱序 | 使用有界 `QThreadPool` 后台调用 `SourceManager::acquireSource`，每窗格维护单调递增 `openRequestId` 与 `std::atomic<bool>` 取消标志 | 64 路并发拉起零卡顿 UI；64 路同 URL 并发直接命中 `SourceManager` 单飞合并；取消或重开时丢弃过期结果并释放源。 |
| **ADR-5** | 极简标题栏与混合容器 | `TitleBar` 保持极简；常用控制放 `ToolsPopup`，深度测试控制放独立非模态可拖拽 `ConcurrencyConsole` | 既不破坏 `mymedia` 极简视觉美感，又允许压测时常驻展开控制台边操作边实时观察画面与 OSD 变化。 |
| **ADR-6** | 极简画布 | 所有布局（1~64 路）窗格仅显示焦点边框 + 中央状态反馈（加载/取消、错误/重试、暂停 HUD、1 画面欢迎/音频卡）；详细指标统一在 OSD 展示 | 保证 32/64 路高密度画面清爽、零 QML 文本渲染开销，焦点与异常状态一目了然。 |
| **ADR-7** | 隐藏窗格生命周期 | 切回小布局（如 16→4→1）时保留隐藏窗格会话并调用 `setVisible(false)`，控制台提供「清理隐藏窗格」与「一键全关」 | 可直接验证引擎 `DecodeTier` 后台降级、音频轨自动回收、隐藏窗格暂停渲染调度与瞬时切回恢复能力。 |
| **ADR-8** | 底栏与播放列表联动 | `ControlBar` 与 `PlaylistDrawer` 始终显示并自动跟随 `focusedPane`；直播流展示 `LIVE` 徽章并禁用进度拖拽 | 保持与 `xmediaplayer` 一致的直觉操作：选中哪格就控制哪格，双击播放列表就在当前焦点窗格打开。 |
| **ADR-9** | 两段式 OSD | 定时刷新两段式文本：上半段全局并发指标（含 `SourceManager` 统计），下半段当前焦点窗格详情 | 在极简画布下完整呈现硬解预算、降级、音频 P99/Underrun、单飞合并、扇出复用与焦点窗格解码渲染状态。 |
| **ADR-10** | CLI 与配置持久化 | 新增 `--layout`、`--mix-all`、`--fill-all`、`--stream-backend` 及多路径参数；`AppConfigStore` 不持久化布局，默认启动保持 1 画面 | 命令行可一条指令直达 16/32/64 路压测，日常双击启动不会意外进入 64 路。 |

---

## 3. 系统分层架构与数据流

```mermaid
flowchart TB
    subgraph QML["apps/player_qt6/qml (MyMedia.Player)"]
        MAIN["Main.qml (Window + Shortcuts + Dialogs)"]
        TB["TitleBar.qml (极简标题栏)"]
        STAGE["MultiPaneStage.qml (1~64路极简画布 + 4态遮罩 + OSD)"]
        CB["ControlBar.qml (跟随焦点窗格 + LIVE 态)"]
        PD["PlaylistDrawer.qml (双击在焦点窗格打开)"]
        TOOLS["ToolsPopup.qml (布局/流/混音/后端/OSD/控制台入口)"]
        CONSOLE["ConcurrencyConsole.qml (独立非模态压测控制台)"]
        STREAM_DLG["OpenStreamDialog.qml (URL输入 + 近期历史)"]
        CTX["StageContextMenu.qml (右键焦点窗格菜单)"]
    end

    subgraph CTRL["apps/player_qt6 (mymedia_player_qt6_core)"]
        MPC["MultiPaneController (唯一统一控制器)"]
        PO["PaneObject[64] (每窗格属性与状态通知)"]
        POOL["QThreadPool (有界异步打开池)"]
        VSYNC["VsyncScheduler (VSync帧拉取调度)"]
        D3D["HostD3D11Device (零拷贝宿主设备)"]
        VI["VideoItem[N] (QQuickRhiItem)"]
        PL["PlaylistModel / AppConfigStore / I18nManager / CliOptions"]
    end

    subgraph ENGINE["libs/engine + libs/protocol + libs/backends/audio_sdl"]
        RT["EngineRuntime (FileDemuxPool + DecodeScheduler + ResourceGovernor)"]
        AR["AudioRouter + SdlAudioDevice (FocusOnly / MixAll)"]
        SM_P["SourceManager (Protocol 后端)"]
        SM_F["SourceManager (FFmpeg 后端)"]
        PF["ProtocolSourceFactory (Boost.Asio RTMP/RTSP/HTTP-FLV)"]
        FF["FfmpegStreamSourceFactory (网络白名单 + AVIOInterruptCB)"]
        SES["PlaybackSession[0..63]"]
    end

    QML --> MPC
    STAGE --> PO
    STAGE --> VI
    MPC --> PO
    MPC --> POOL
    MPC --> VSYNC
    MPC --> D3D
    MPC --> PL
    MPC --> RT
    MPC --> AR
    POOL --> SM_P
    POOL --> SM_F
    SM_P --> PF
    SM_F --> FF
    RT --> SES
    VSYNC -->|pollDueFrame| SES
    VSYNC -->|submitGpuFrame / onVideoFrame| VI
```

### 线程边界与安全不变量
1. **Qt 主线程（GUI Thread）**：独占 `MultiPaneController`、`PaneObject`、QML 属性读写、`VsyncScheduler` 的 `pollDueFrame()` 消费与 `PlaylistModel`。
2. **后台打开线程池（`QThreadPool`）**：仅执行阻塞的 `SourceManager::acquireSource(url, outSource)`，完成后通过 `QMetaObject::invokeMethod(this, ..., Qt::QueuedConnection)` 将 `(paneIndex, openRequestId, status, source)` 切回主线程。
3. **Engine / Protocol / Audio 线程**：
   - `PlaybackSession` 回调观察者（`IPlayerObserver::onEvent`）通过 `QueuedConnection` 投递到主线程（携带 `paneIndex` 与 `sessionGeneration`），绝不直接在解码线程触碰 QObject。
   - `AudioRouter` 在 SDL 音频回调线程保持 RT-Safe 无锁混音，不反向调用任何 Qt API。
4. **退出顺序（`shutdown()`）**：
   - 置 `m_shutdown = true` 并取消所有在途打开令牌 → 停止定时刷新与 `VsyncScheduler` → 等待后台打开线程池排空（带已取消令牌快速返回）→ 停止 `AudioRouter` → 关闭全部 64 个 `PlaybackSession` 并清空 `VideoItem` → `m_runtime->shutdown()` → `m_runtime->detachAudioDevice()` → 保存配置。

---

## 4. 底层引擎与协议层适配设计

### 4.1 `libs/engine`：新增可取消 FFmpeg 网络流源工厂
现有 `Demuxer::open(url)` 固定了 `protocol_whitelist = "file"`，保留不变以维持本地文件默认安全边界。

#### 改动点
1. **`libs/engine/src/demuxer.h` / `demuxer.cpp`**：
   - 新增内部选项结构 `DemuxerOpenOptions`：
     ```cpp
     struct DemuxerOpenOptions
     {
         bool allowNetworkProtocols{false};
         int64_t rwTimeoutUs{kDefaultNetworkTimeoutUs}; // 例如 10'000'000 (10s)
         std::shared_ptr<std::atomic<bool>> cancelFlag{};
     };
     ```
   - `Demuxer::open(const std::string& url, const DemuxerOpenOptions& options = {})`：
     - 当 `options.allowNetworkProtocols == false`：保持现有 `protocol_whitelist = "file"` 完全不变。
     - 当 `options.allowNetworkProtocols == true`：
       - 设置安全白名单：`file,http,https,tcp,tls,rtmp,rtsp,udp,rtp,crypto`；
       - 设置网络超时选项（`rw_timeout` / `stimeout`）；
       - 为 `AVFormatContext` 挂载 `interrupt_callback`（读取 `options.cancelFlag->load(std::memory_order_acquire)`），一旦用户点击取消或停播，阻塞在 `avformat_open_input` / `avformat_find_stream_info` / `av_read_frame` 中的 FFmpeg 调用可立即中断返回 `ErrorCode::Aborted`。
2. **`libs/engine/src/ffmpeg_file_source.h` / `ffmpeg_file_source.cpp`**：
   - 扩展 `FFmpegFileSource` 构造/打开支持 `DemuxerOpenOptions`（并在 `cancel()` 时置位内部的 `m_cancelFlag` 供 `AVIOInterruptCB` 立即感知）。
   - `capabilities()` 根据是否网络流且 `durationSec <= 0`（或无 seek 能力）准确设置 `isLive` 与 `isSeekable`（如 `rtmp://` / `rtsp://` 或 `durationSec <= 0` 的网络流标记 `isLive = true, isSeekable = false`）。
3. **`libs/engine/include/mymedia/engine/source_manager.h` / `source_manager.cpp`**：
   - 公开导出工厂函数：
     ```cpp
     MYMEDIA_ENGINE_API std::shared_ptr<IMediaSourceFactory> createFfmpegStreamSourceFactory();
     ```
   - 同时为 `SourceManager::acquireSource` 或新建的打开上下文支持传入外部取消检查（若工厂创建前已被取消可直接返回 `Aborted`）。

### 4.2 `apps/player_qt6`：构建与动态库部署更新
1. **`apps/player_qt6/CMakeLists.txt`**：
   - `target_link_libraries(mymedia_player_qt6_core PUBLIC ...)` 新增链接 `mymedia::protocol`；
   - 源码列表移除 `player_controller.cpp/h`，新增 `pane_object.cpp/h`（或合入 `multi_pane_controller.h/.cpp` 视体量拆分，推荐独立 `pane_object.h/.cpp` 保持单文件职责清晰）；
   - `QML_FILES` 更新为：
     - 移除 `qml/VideoStage.qml`、`qml/MultiPaneGrid.qml`
     - 新增 `qml/MultiPaneStage.qml`、`qml/ConcurrencyConsole.qml`、`qml/OpenStreamDialog.qml`
   - `POST_BUILD` 部署命令新增 `-DPROTOCOL_DLL=$<TARGET_FILE:mymedia_protocol>`。
2. **`apps/player_qt6/deploy_qt6_player.cmake`**：
   - `if(SHARED)` 分支追加 `"${PROTOCOL_DLL}"` 拷贝，确保独立运行目录包含 `mymedia_protocol.dll`。

---

## 5. 统一控制器层设计（`MultiPaneController` + `PaneObject`）

### 5.1 双后端 `SourceManager` 隔离策略
`MultiPaneController` 持有两套独立的源管理器：
- `m_protocolSourceManager`：注入 `mymedia::protocol::ProtocolSourceFactory`（默认，走 Boost.Asio 异步拉流 `rtmp://` / `rtsp://` / `http://` FLV，本地文件回退 `createLocalFileSourceFactory()`）。
- `m_ffmpegSourceManager`：注入 `mymedia::engine::createFfmpegStreamSourceFactory()`（对照测试 FFmpeg 直拉）。

`streamBackend` 枚举/属性支持 `"protocol"`（默认）与 `"ffmpeg"`：
- 切换 `streamBackend` 仅影响后续新打开（含重连/重试/填充）的窗格，不强行中断已播放的窗格；
- 两个 `SourceManager` 独立维护 `LiveStreamHub` 注册表，确保同一 URL 在两个后端之间绝不串用上游连接；
- OSD 中汇总展示当前激活后端（以及两套 `SourceManager` 合并后的统计：总上游打开数、单飞合并数、LiveHub 活跃数、复用次数、活跃订阅数）。

### 5.2 `PaneObject` 设计（`apps/player_qt6/pane_object.h/.cpp`）
每个窗格 `0..63` 对应一个持久存在的 `PaneObject`（生命周期归属 `MultiPaneController`），供 QML 的 `Repeater` 与焦点绑定直接读取，**不在 64 路切布局时反复销毁重建 QObject**。

#### 暴露属性（`Q_PROPERTY`）
| 属性 | 类型 | 信号 | 说明 |
| :--- | :--- | :--- | :--- |
| `paneIndex` | `int` (`CONSTANT`) | - | 窗格索引 `0..63` |
| `stateName` | `QString` | `stateChanged` | `Idle` / `Opening` / `Playing` / `Paused` / `EndOfFile` / `Stopped` / `Error` |
| `opening` | `bool` | `stateChanged` | 是否处于后台异步打开中 |
| `playing` | `bool` | `stateChanged` | 是否播放中 |
| `paused` | `bool` | `stateChanged` | 是否暂停中 |
| `hasError` | `bool` | `stateChanged` | 是否处于错误态 |
| `errorMessage` | `QString` | `stateChanged` | 错误详情（URL 已脱敏） |
| `hasMedia` / `hasVideo` / `hasAudio` | `bool` | `mediaChanged` | 媒体流存在标记 |
| `isLive` / `seekable` | `bool` | `mediaChanged` | 直播标记与是否支持 Seek |
| `title` / `displaySource` | `QString` | `mediaChanged` | 展示标题（文件名或脱敏流地址） |
| `positionSec` / `durationSec` | `double` | `positionChanged` | 当前时钟与总时长（秒） |
| `muted` / `solo` / `gain` | `bool` / `bool` / `double` | `audioChanged` | 单窗格音频控制 |
| `visibleInGrid` | `bool` | `stateChanged` | 当前是否在网格或放大态可见 |
| `hwDecodePreference` | `int` | `policyChanged` | `Auto(0)` / `ForceHw(1)` / `ForceSw(2)` |
| `decodeTierPolicy` | `int` | `policyChanged` | `Auto(0)` / `ForceFull(1)` / `ForceKeyframes(2)` / `ForcePaused(3)` |
| `hwActive` / `decodeTierName` | `bool` / `QString` | `metricsChanged` | 实时硬解激活状态与当前解码档位 |

### 5.3 `MultiPaneController` 统一契约（`apps/player_qt6/multi_pane_controller.h/.cpp`）

#### 核心常量（严禁魔法数字）
- `kMaxMultiPanes = 64`
- `kOpenThreadPoolMaxThreads = 12`（有界异步打开线程上限，兼顾高并发与避免线程风暴）
- `kMetricsRefreshIntervalMs = 250`（OSD 与焦点进度刷新间隔）
- `kSeekPreviewThrottleMs = 50`（进度条拖拽 `KeyFrame` 预览节流）
- `kRecentUrlsMaxCount = 12`（近期网络流 URL 快捷复选上限）
- `kMaxTrackGain = 1.0`

#### QML 属性（`Q_PROPERTY`）
- **布局与焦点**：
  - `layoutCount`（`1 | 4 | 9 | 16 | 32 | 64`，默认 `1`）
  - `focusPane`（`0..63`，默认 `0`）
  - `zoomedPane`（`-1` 或 `0..63`）
  - `focusedPaneObject`（`PaneObject*`，指向 `m_panes[m_focusPane].object`）
  - `hiddenActiveCount`（`int`，当前不可见但仍存活的后台会话数，用于提示可清理隐藏窗格）
- **焦点窗格代理属性（兼容 `ControlBar` / `StageContextMenu` / `TitleBar`）**：
  - `stateName`、`opening`、`playing`、`paused`、`hasError`、`errorMessage`、`hasMedia`、`hasVideo`、`hasAudio`、`isLive`、`seekable`、`title`、`currentPath`、`positionSec`、`durationSec`、`muted`、`volume`（映射到焦点窗格 gain `0.0..1.0` 或全局主音量，见下文说明）、`solo`
- **全局播放与音频控制**：
  - `audioMixMode`（`0 = FocusOnly`，`1 = MixAll`）
  - `streamBackend`（`"protocol"` / `"ffmpeg"`）
  - `loopMode`（`StopAtEnd=0` / `LoopPlaylist=1` / `LoopSingle=2`）
  - `recentUrls`（`QStringList`，内存中维护近期打开的网络流 URL 列表，脱敏展示或原值重用）
  - `playlistModel`（`PlaylistModel*`）
- **观测与偏好设置**：
  - `osdVisible`（`bool`）、`osdSummary`（`QString`，两段式实时文本）
  - `rhiBackend`（`QString`）、`windowWidth`、`windowHeight`、`fontFamily`
  - `runtimeActiveSessions`、`runtimeVisibleSessions`、`runtimeHwSessions`、`runtimeDegradedSessions`、`audioCallbackP99Us`、`audioUnderrunCount`、`workingSetMiB`

> **音量映射清晰约定**：
> `ControlBar` 的音量滑块（`0.0..1.0`）直接控制**焦点窗格**的 `gain`（同步到 `AudioRouter::setTrackGain`），并在单画面或修改默认音量时同步保存为新窗格默认音量到 `AppConfigStore`；在 `ConcurrencyConsole` 中焦点窗格还可进一步微调至 `0.0..2.0` 增益以及切换 `Mute` / `Solo`。

#### QML 可调用方法（`Q_INVOKABLE`）
1. **窗格查询与挂载**：
   - `PaneObject* pane(int index) const`
   - `void attachPaneVideoItem(int index, VideoItem* item)` / `void detachPaneVideoItem(int index, VideoItem* item)`
2. **布局与焦点**：
   - `void setLayoutCount(int count)`
   - `void setFocusPane(int index)`
   - `void toggleZoomPane(int index)`
   - `void clearHiddenPanes()`（关闭所有 `!visible` 的后台窗格会话）
3. **打开、填充与取消**：
   - `bool openPane(int index, const QString& pathOrUrl)`（异步打开到本地文件或网络流）
   - `bool openFocused(const QString& pathOrUrl)`（在当前焦点窗格打开）
   - `bool openFilesFromPane(int startIndex, const QList<QUrl>& urls)`（多选/拖放多个文件：1 个文件打开到 `startIndex`；多个文件按 `startIndex, startIndex+1, ...` 顺序填入当前布局内窗格，并同步加入播放列表）
   - `bool openFiles(const QList<QUrl>& urls)`（等价于 `openFilesFromPane(m_focusPane, urls)`）
   - `int fillCurrentGrid(const QString& pathOrUrl)`（**一键填满当前网格**：把单个本地文件或网络流循环打开到 `0 .. layoutCount-1` 全部窗格）
   - `int fillCurrentGridWithUrls(const QList<QUrl>& urls)`（将选中的多个本地文件循环填满 `0 .. layoutCount-1`）
   - `bool retryOpen(int index = -1)`（`-1` 默认重试焦点窗格）
   - `void cancelPaneOpen(int index)` / `void closePane(int index)`
4. **单窗格 / 焦点播控与 Seek**：
   - `void togglePlayPause()` / `void setPanePaused(int index, bool paused)` / `void stop()` / `void replay()`
   - `void beginSeekDrag()` / `void seekDragTo(double seconds)` / `void endSeekDrag(double seconds)` / `void seekAccurate(double seconds)` / `void seekRelative(double deltaSeconds)`（仅当焦点窗格 `seekable && !isLive` 时生效）
   - `bool playPlaylistIndex(int index)` / `bool playNext()` / `bool playPrevious()`（作用于焦点窗格）
   - `void cycleLoopMode()`
5. **音频路由控制**：
   - `void setAudioMixMode(int mode)`
   - `void setPaneMuted(int index, bool muted)` / `void toggleMute()`（焦点静音）
   - `void setPaneSolo(int index, bool solo)`
   - `void setPaneGain(int index, double gain)` / `void adjustVolume(double delta)`
6. **深度测试全局批控与策略**：
   - `void playAllPanes()` / `void pauseAllPanes()` / `void stopAllPanes()` / `void closeAllPanes()`
   - `void setPaneHwDecodePreference(int index, int pref)` / `void setAllPanesHwDecodePreference(int pref)`
   - `void setPaneDecodeTierPolicy(int index, int policy)` / `void setAllPanesDecodeTierPolicy(int policy)`
7. **生命周期与配置**：
   - `void saveWindowSize(int width, int height)` / `void shutdown()`

### 5.4 异步打开与取消时序图

```mermaid
sequenceDiagram
    participant UI as QML / 用户操作
    participant MPC as MultiPaneController (GUI线程)
    participant Pool as QThreadPool (后台打开线程)
    participant SM as SourceManager (单飞/扇出)
    participant Ses as PlaybackSession

    UI->>MPC: openPane(index, url) / fillCurrentGrid(url)
    MPC->>MPC: 关闭旧会话; reqId = ++pane.openRequestId
    MPC->>MPC: pane.opening = true, state = "Opening" (通知 UI 显示加载遮罩)
    MPC->>Pool: 投递异步任务 (index, reqId, url, backend, cancelToken)

    alt 用户中途点击「取消」或重开该窗格
        UI->>MPC: cancelPaneOpen(index) / openPane(index, newUrl)
        MPC->>MPC: cancelToken->store(true); ++pane.openRequestId
        MPC->>MPC: pane.opening = false, state = "Stopped"
    end

    Pool->>SM: acquireSource(url, outSource)
    Note over Pool,SM: 64路同直播URL并发时自动单飞合并为1条上游连接 + LiveStreamHub扇出
    SM-->>Pool: return (status, source)
    Pool-->>MPC: QueuedConnection: finishAsyncOpen(index, reqId, status, source)

    alt reqId != pane.openRequestId || m_shutdown
        MPC->>MPC: 丢弃过期结果 (source->cancel() 并释放)
    else status 失败
        MPC->>MPC: pane.opening = false, state = "Error", errorMessage = 脱敏错误
    else status 成功
        MPC->>Ses: createSession() -> openWithSource(source, nullptr, observer)
        MPC->>Ses: 应用 visible / priority / hwPref / decodeTierPolicy -> start()
        MPC->>MPC: 注册 VsyncScheduler + syncAudioTracks()
        MPC->>MPC: pane.opening = false, state = "Playing" (隐藏遮罩并开始出画)
    end
```

---

## 6. QML 界面模块化设计与交互规范

### 6.1 模块清单与职责划分
保持 `apps/player_qt6/qml/` 高度模块化，延续现有暗色极简 `Theme.qml` Design Tokens：

| QML 文件 | 变更类型 | 职责说明 |
| :--- | :--- | :--- |
| `Main.qml` | 修改 | 注入唯一 `MultiPaneController`；挂载 `TitleBar`、`MultiPaneStage`、`ControlBar`、`PlaylistDrawer` 及 6 个按需 `Loader`（`StageContextMenu`、`ToolsPopup`、`ConcurrencyConsole`、`OpenStreamDialog`、`ShortcutsPopup`、`FontSettingsPopup`）；统一快捷键路由。 |
| `TitleBar.qml` | 微调 | **保持极简**：左侧 Emblem，中间显示当前焦点窗格标题（多画面时带轻量前缀如 `[#3] title`），右侧保持打开文件 / Tools(`...`) / 置顶 / 最小化 / 最大化 / 关闭按钮。 |
| `MultiPaneStage.qml` | **新增**（替代 `VideoStage.qml` + `MultiPaneGrid.qml`） | 承载 `1 / 4 / 9 / 16 / 32 / 64` 路统一极简网格（`32` 路使用 `8×4`，其余 `ceil(sqrt(N))` 网格）；单格内仅放 `VideoItem`、焦点边框、1 画面欢迎卡/纯音频卡、中央加载/取消遮罩、错误/重试卡片、暂停 HUD 动效、每格 `DropArea` 与 `TapHandler`；舞台右上角叠加 `OsdPanel`。 |
| `ToolsPopup.qml` | 升级 | 保留现有菜单结构并扩充高频项：① 紧凑布局选择行（`1 / 4 / 9 / 16 / 32 / 64` 药丸按钮）；② 打开网络流（`Ctrl+U`）；③ 音频混音模式切换（`Focus only` / `Mix all`）；④ 拉流后端切换（`Protocol` / `FFmpeg`）；⑤ 打开「并发控制台」（`Ctrl+Shift+M`）；⑥ 既有项（统计 OSD、语言、字体、快捷键）。 |
| `OpenStreamDialog.qml` | **新增** | 轻量模态弹窗（`Ctrl+U` 或从 `ToolsPopup` / 右键菜单触发）：URL 输入框（`rtmp://` / `rtsp://` / `http://`）+ 后端标签提示 +「在焦点窗格打开」/「填满当前网格」两个按钮 + 近期打开的流 URL 快捷点击列表。 |
| `ConcurrencyConsole.qml` | **新增** | **独立非模态可拖拽浮动控制台**（`Ctrl+Shift+M` 切换，默认停靠舞台左侧或右上偏移处，支持标题栏拖拽且限制在窗口边界内，不拦截画布点击）：分组呈现深度测试控制（见 6.2）。 |
| `ControlBar.qml` | 修改 | 绑定 `MultiPaneController` 的焦点窗格属性；直播流（`controller.isLive`）在时间区域展示紧凑 `LIVE` 徽章并禁用进度条拖拽；播放/暂停/停止/音量/静音/循环全部作用于焦点窗格。 |
| `PlaylistDrawer.qml` | 微调 | 改绑 `MultiPaneController`；双击条目在当前焦点窗格播放。 |
| `StageContextMenu.qml` | 修改 | 改绑 `MultiPaneController`；补充「打开网络流（`Ctrl+U`）」、「放大/还原当前窗格」（`layoutCount > 1` 时可见）、「关闭当前窗格」、「并发控制台（`Ctrl+Shift+M`）」。 |
| `ShortcutsPopup.qml` | 更新 | 同步展示新增快捷键（`Ctrl+U`、`Ctrl+Shift+M`、`Alt+1..6`）。 |

### 6.2 独立浮动控制台（`ConcurrencyConsole.qml`）功能分区
采用紧凑暗色卡片风（宽约 `340px`，高度自适应且不超过窗口高度的 80%，超出时内部 `Flickable` 滚动），分 4 个清晰区块：

1. **布局与批量填充（Layout & Fill）**：
   - 布局切换按钮组：`1` / `4` / `9` / `16` / `32` / `64`（高亮当前布局，显示隐藏存活会话数提示）。
   - 流地址输入行：`CinemaTextField` +「打开焦点格」+「填满网格」按钮 + 近期 URL 快捷芯片（点击一键填入输入框）。
   - 文件填充行：「多文件顺序填充」（调多选 `FileDialog`）+「单文件填满网格」（选 1 个文件铺满当前所有格）。
2. **全局批量控制（Batch Controls）**：
   - 5 个紧凑动作按钮：`全播（Play All）`、`全暂停（Pause All）`、`全停（Stop All）`、`清理隐藏（Clear Hidden，带数量徽标）`、`全关（Close All）`。
3. **音频与拉流后端（Audio & Stream Backend）**：
   - 混音模式分段按钮：`Focus Only` / `Mix All`。
   - 当前焦点窗格（`#N`）快捷音频控制：`Mute` 开关、`Solo` 开关、增益滑块（`0% ~ 200%`）。
   - 拉流后端分段按钮：`Protocol (Asio)` / `FFmpeg`。
4. **解码与降级策略（Decode & Degradation Policy）**：
   - 作用范围切换：`焦点窗格（Focus）` / `全部窗格（All）`。
   - 硬解偏好分段按钮：`Auto` / `Force HW` / `Force SW`。
   - 解码档位策略分段按钮：`Auto` / `Full` / `Keyframes` / `Paused`。

### 6.3 窗格鼠标、拖放与快捷键交互矩阵

| 交互操作 | 1 画面 / 双击放大态 | 多画面网格态（4~64 路） |
| :--- | :--- | :--- |
| **左键单击** | 已有媒体时切换焦点窗格播放/暂停（带暂停 HUD 动效） | 点击**非焦点窗格**→仅切换焦点；点击**已聚焦窗格**→不误触或保持聚焦（按已确认策略：未聚焦切焦点，1 画面/放大态单击播/停） |
| **左键双击** | 切换窗口全屏 / 退出全屏 | 切换放大该窗格 / 还原网格（自动调用 `applyVisibility()` 降级被遮挡窗格） |
| **右键单击** | 弹出 `StageContextMenu` | 选中该窗格为焦点并弹出 `StageContextMenu` |
| **滚轮上下** | 调节焦点窗格音量（±5%） | 调节当前焦点窗格音量（±5%） |
| **文件拖放到窗格 `#k`** | 单文件直接打开；多文件打开首项并全加入列表 | 单文件在 `#k` 打开；多文件从 `#k` 起依次填入 `#k, #k+1, ...` 并加入列表 |
| **`Space` / `Left` / `Right` / `M` / `R`** | 作用于焦点窗格（直播时忽略 Left/Right Seek） | 作用于焦点窗格（当文本输入框无焦点时生效） |
| **`Ctrl+O`** | 打开本地文件到焦点窗格（多选时顺序填充） | 同左 |
| **`Ctrl+U`** | 弹出 `OpenStreamDialog` 并聚焦 URL 输入框 | 同左 |
| **`Ctrl+Shift+M`** | 开关独立浮动控制台 `ConcurrencyConsole` | 同左 |
| **`Alt+1` .. `Alt+6`** | 快捷切换 `1 / 4 / 9 / 16 / 32 / 64` 布局 | 同左 |
| **`O` / `F` / `Esc`** | 开关 OSD / 开关全屏 / 按层级关闭弹窗、抽屉或退出全屏 | 同左（若处于放大态，`Esc` 优先还原网格） |

### 6.4 极简画布在 32/64 路下的视觉与性能保障
- **零常驻角标**：网格内不创建 64 份常驻文本标签，仅渲染 `VideoItem` + 1px 暗分隔线 / 2px 焦点边框；
- **按需状态覆盖层**：加载遮罩、错误卡片、暂停 HUD 均通过 `visible` 与小窗格自适应缩放（如 `Math.min(1, width / 260, height / 180)`）显示；在极小窗格（如 64 路 `< 180px` 宽）下自动切换为紧凑居中图标/单行提示，避免卡片被裁切溢出；
- **隐藏窗格零渲染开销**：放大单窗格或缩减布局时，非可见 `VideoItem` 设置 `visible: false` 并触发 `setPaneActive(false)` 与 `VsyncScheduler::setPaneVisible(index, false)`。

---

## 7. 两段式实时并发观测 OSD 设计

`OsdPanel`（复用既有 `qml/components/OsdPanel.qml`，适当放宽最大宽度至 `Theme.osdWidth = 380`）每 `250ms` 在 `osdVisible == true` 时刷新一次，采用等宽数字（`tnum`）分两段呈现：

```text
[Global Runtime]
Layout: 16 (Active 16 / Visible 16 / Hidden 0)
Decode: HW 8 / SW 8 / Degraded 2 | RHI: D3D11
Audio:  FocusOnly | P99 182.4 us | Underrun 0
Memory: Working Set 642.5 MiB | Queued 14.2 MiB
Source: Protocol | Upstream 1 | Merged 15 | Hubs 1 (Reuse 15 / Subs 16)

[Focus Pane #3]
Source: rtmp://127.0.0.1:1935/live/test (LIVE)
State:  Playing | HW (D3D11VA) | Tier: Full
Rate:   Decode 29.9 fps | Render 29.8 fps | Drop 0
Buffer: Packets 18 (142 KiB) | Audio: Active (Gain 100%)
Clock:  00:12.48 | Epoch 1
```

- 所有字段标题走 `qsTr()` 国际化映射（中英实时切换同步更新 OSD 文案）。
- URL 均经 `mymedia::engine::redactUrlForLog()` 脱敏后再进入 UI 展示，防止携带鉴权 Token 泄漏。

---

## 8. CLI 启动参数与配置持久化设计

### 8.1 新增 CLI 参数（`apps/player_qt6/cli_options.h/.cpp`）
在保留原有 `--rhi`、`--language`、`--config-dir`、`--log-file`、`--auto-exit`、`--max-duration-ms`、`--osd`、`--help` 的基础上，新增：

| 参数 | 格式 | 默认值 | 说明 |
| :--- | :--- | :--- | :--- |
| `--layout` | `1\|4\|9\|16\|32\|64` | `1` | 启动时直接切到指定多画面布局 |
| `--mix-all` | 布尔开关 | `false` | 启动时启用 `AudioMixMode::MixAll` 全局混音 |
| `--fill-all` | 布尔开关 | `false` | 将传入的媒体路径/URL 循环填满当前 `--layout` 全部窗格 |
| `--stream-backend` | `protocol\|ffmpeg` | `protocol` | 启动时指定网络流拉流后端 |
| `[media...]` | 0..N 个位置参数 | 空 | 传入本地路径或流 URL：不带 `--fill-all` 时从 `#0` 依次打开到各窗格；带 `--fill-all` 时循环填满全部布局窗格 |

**典型体验命令示例**：
- 16 路同直播流单飞扇出压测：`mymedia_player_qt6 --layout 16 --fill-all --osd rtmp://127.0.0.1:1935/live/test`
- 64 路本地文件硬解预算 + 降级压测：`mymedia_player_qt6 --layout 64 --fill-all --osd D:\videos\sample.mp4`
- 对照 FFmpeg 后端拉流：`mymedia_player_qt6 --layout 4 --fill-all --stream-backend ffmpeg --osd rtsp://127.0.0.1:8554/stream`

### 8.2 配置持久化（`AppConfigStore`）
- 保持原有字段（`language`、`fontFamily`、`volume`、`muted`、`loopMode`、`windowSize`、`playlist`）完全兼容，**不持久化 `layoutCount` 与 `audioMixMode`**，保证日常启动默认为清爽的 1 画面与 `FocusOnly`。

---

## 9. 分阶段实施计划与测试验收矩阵

### 9.1 分阶段实施步骤
| 阶段 | 涉及模块 | 核心交付 |
| :--- | :--- | :--- |
| **Phase 1：引擎与构建底座** | `libs/engine`、`apps/player_qt6/CMakeLists.txt`、`deploy_qt6_player.cmake` | 实现 `DemuxerOpenOptions`（安全网络白名单 + `AVIOInterruptCB`）、`createFfmpegStreamSourceFactory()`；`player_qt6` 链接并部署 `mymedia::protocol`。 |
| **Phase 2：统一控制器与异步打开** | `apps/player_qt6/pane_object.*`、`multi_pane_controller.*`、`cli_options.*`、`main.cpp` | 移除旧 `PlayerController`；落地 `PaneObject` + 统一 `MultiPaneController`（双 `SourceManager`、有界 `QThreadPool` 异步打开/取消、焦点代理、批控、硬解/降级策略、两段式 OSD、新 CLI 参数）。 |
| **Phase 3：QML 界面与多语言** | `apps/player_qt6/qml/*`、`translations/player_qt6_zh_CN.ts` | 实现 `MultiPaneStage.qml`、`OpenStreamDialog.qml`、`ConcurrencyConsole.qml`；升级 `Main.qml`、`ToolsPopup.qml`、`ControlBar.qml`、`StageContextMenu.qml`、`PlaylistDrawer.qml`、`ShortcutsPopup.qml`；补齐全部中英文翻译与 `qmllint` 检查。 |
| **Phase 4：测试回归与验收** | `tests/libs/engine/`、`tests/apps/player_qt6/` | 补齐单元测试、全量编译与 `ctest` 回归，完成真机/无头 UI 启动与多路并发体验验证。 |

### 9.2 单元测试与验收矩阵
| 测试文件 | 覆盖重点 |
| :--- | :--- |
| `tests/libs/engine/case_source_manager.cpp` | 补充 `createFfmpegStreamSourceFactory()` 验证：默认 `Demuxer::open` 仍拒绝网络协议；网络工厂支持可取消阻塞（`cancel()` 中断）及与 `ProtocolSourceFactory` 隔离 `SourceManager`。 |
| `tests/apps/player_qt6/case_cli_options.cpp` | 覆盖 `--layout`（含合法 1/4/9/16/32/64 与非法值报错）、`--mix-all`、`--fill-all`、`--stream-backend`、多位置参数解析。 |
| `tests/apps/player_qt6/case_multi_pane_controller.cpp`（合并原 `case_player_controller.cpp`） | 1. 单路全部回归（打开/播放/暂停/Seek 拖拽与精确落点/3 态循环/播放列表/音量静音/配置保存/错误重试）；<br>2. 异步打开、代次防乱序与取消（取消进行中的打开不污染后续会话）；<br>3. 双后端切换与 `SourceManager` 隔离；<br>4. 布局 1~64 切换、焦点/放大、隐藏窗格 `setVisible(false)` 保留降级与 `clearHiddenPanes()`；<br>5. `fillCurrentGrid` / `playAll` / `pauseAll` / `stopAll` / `closeAll`、硬解偏好与 `DecodeTierPolicy` 策略下发；<br>6. 音频 `FocusOnly / MixAll`、焦点 `Mute / Solo / Gain` 与两段式 OSD 文本格式。 |
| **手动界面体验清单** | 1. 单画面极简播放、拖拽 Seek、播放列表与中英切换无退化；<br>2. 通过 `ToolsPopup` 切 4/16/64 路，打开 `ConcurrencyConsole` 一键填满本地视频，观察 OSD 硬解上限（8 路）与软解/降级动态收敛；<br>3. 输入 `rtmp://` / `rtsp://` / `http://` FLV 流并一键填满 16 路，在 OSD 观察 `Upstream: 1`、`Merged` 与 `Hubs: 1` 的单飞扇出效果，切换 `Protocol / FFmpeg` 后端对比体验；<br>4. 16 路切回 4 路再切回 16 路，验证隐藏窗格降级与瞬时恢复，点击「清理隐藏」验证内存回落。 |
