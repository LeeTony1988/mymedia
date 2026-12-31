# MyMedia 演进路线图与架构基线

> 2026-12-31 更新。并发重构已覆盖 Phase 0–7，当前渲染基线为双设备共享纹理。

## 技术栈基线（已确认）

- **仓库**：独立 Git 仓库，根目录路径由本地工作区决定
- **语言标准**：C++17
- **构建系统**：CMake 3.28+ / Ninja Multi-Config / `CMakePresets.json` + `CMakeUserPresets.json`
- **编译器**：MinGW64 GCC 14.2（兼容 MSVC / Linux GCC 预设结构）
- **核心依赖**：
  - 媒体引擎：FFmpeg（安装目录通过 `CMakeUserPresets.json` 的 `FFMPEG_ROOT` 配置）
  - 音频与原型显示：SDL2（安装目录通过 `CMakeUserPresets.json` 配置）
  - 现代 UI（M4 起）：Qt6（安装目录通过 `CMakeUserPresets.json` 配置）
  - 日志：spdlog（安装目录通过 `CMakeUserPresets.json` 配置）
  - 单元测试：GoogleTest（安装目录通过 `CMakeUserPresets.json` 配置）

## 协作原则

每个里程碑严格按 **设计讨论 → 架构拍板 → 最小实现与测试验证 → 复盘** 推进，所有核心模块边界和数据结构由架构负责人确认后再编码。

## 里程碑规划

| 阶段 | 状态 | 目标 |
| :--- | :---: | :--- |
| **M0：工程骨架** | 已完成 | 搭建参考 xmedia 风格的独立 CMake/Presets 目录结构，打通 FFmpeg/SDL2/spdlog/GTest 编译与测试 |
| **M1：最小可播原型** | 已完成 | 单路本地文件解封装 + 软解音视频 + 最简音画同步 + SDL2 画面与声音输出 |
| **M2：完整单路点播** | 已完成 | 已实现暂停/恢复、Seek、代次（Epoch）控制、队列刷新与时钟重置，完成 `PlayerControl` / `PlayerPipeline` / `Player` 三模块拆分，提供 `mymedia_player_sdl_core`，101+ 项测试通过 |
| **M3：音频后端解耦与 Qt6/QML 界面（提前落地）** | 已完成 | 已提炼 `libs/backends/audio_sdl`（补齐音量/静音），清理 `apps/player_sdl`；完成 Qt6.9 Quick/RHI（`YUV420P`/`NV12` GPU Shader）深灰简约模块化 QML 界面、本地播放列表、3 态循环、OSD 与中英多语言（详见 [architecture_qt6_ui.md](architecture_qt6_ui.md)） |
| **M4：硬解共享输出与字幕** | 已落地（现行实现） | D3D11VA 解码后一次 GPU 拷贝到共享槽，Qt 导入 NV12/P010，失败可回退软解。字幕功能尚未实现 |
| **M5：多路与实时混音** | 已落地（现行实现） | 已落地 `EngineRuntime` / `PlaybackSession` 多实例会话、1/4/9/16/32/64 路窗格、`AudioRouter` RT-Safe 混音、焦点音频与无头多流测试 |
| **M6：网络流与直播** | 已落地（现行实现） | `SourceManager` 仅复用 PushAsync 直播上游，`LiveStreamHub` 扇出订阅。直录由 `EngineRuntime` 分配预算。FFmpeg 网络源支持超时与取消，按会话独立拉取 |
| **M7：自研协议（默认构建）** | 已落地（现行实现） | 可选 `libs/protocol` 通过 Boost.Asio 运行 RTMP、RTSP、HTTP-FLV 客户端并管理重连。HTTPS、HLS 等回落到 FFmpeg，解析器和回环测试覆盖两条路径 |

## 并发重构进展

[架构决策与实现](architecture_concurrency_refactor.md) 记录各阶段的验收条件。下表记录已落地的功能。

| 阶段 | 状态 | 现行实现 |
| --- | --- | --- |
| Phase 4 | 已落地 | ADR-CR-06 于 2026-12-31 修订。解码与 Qt 渲染各用独立设备，常规播放每帧一次 GPU 拷贝、零 CPU 回读，`IDXGIKeyedMutex` 同步。按每路 DPB（最少表面数加 4，限 8–64）和最多 12 个共享槽估算显存，暂停快照另计。 |
| Phase 6 | 已落地 | 协议 I/O 由运行时托管，默认构建协议模块，压测记录线程、播放进度与内存。 |
| Phase 7 | 已落地 | 桌面交互与 D3D11 分别使用 `-UiSuite` 和 `-D3D11Suite`，与离屏 fast 回归分开验收。 |

Phase 3 已移除全局自动降档。只读 `ResourceMonitor` 按需采样进程 CPU、工作集和本地显存，内存压力达到 Critical 时拒绝新会话并收紧包队列。各路按可见会话数分配缓冲，软解线程预算使用可见在播会话数与正在打开的可见会话数中的较大值，避免隐藏对象挤压稳态可见路。焦点路优先获得硬解席位。Auto 模式下，仅本路时钟落后超过 200 ms 且持续 1 秒时跳过非参考帧，落后低于 40 ms 即恢复完整解码。

## 当前精简边界（Phase 2–3）

`PlaybackSession` 统一提交生命周期、epoch、源订阅与关闭。`SessionVideo` 持有视频解码器、硬解席位和帧环，`SessionAudio` 管理音轨、PCM、变速与排空。`PaneSession` 管理单窗请求与播放意图，`PaneObject::applySnapshot` 先提交再通知。`VideoItemRenderer` 负责 QRhi 绘制，`D3D11FrameImporter` 导入共享纹理并在暂停时生成独立快照。

Windows 先执行 `cmake --build --preset mingw64-laptop-debug`，再通过 `pwsh -File scripts/run_desktop_tests.ps1` 分别运行离屏综合测试（附 `-Platform offscreen -Backend null -Filter ...`）、`-UiSuite` 和 `-D3D11Suite -D3D11Debug`。后两组需解锁桌面。连续 seek 样片由 `MYMEDIA_D3D11_SEEK_MEDIA` 或 `build/core-jank-media/jank_1080p30_h264.mp4` 提供，核验时检查 GoogleTest 跳过清单。

## M1 历史实现与验证

> 详细架构图、线程数据流与 FFmpeg 隔离设计见 [architecture_m1.md](architecture_m1.md)。

| 层次 | 职责 |
| :--- | :--- |
| `libs/base` | 集中管理跨 DLL 的 spdlog 日志实例，提供状态码和支持 EOF、取消的有界队列 |
| `libs/engine` | 对外（`include/`）暴露零 FFmpeg 的媒体数据、输出接口、`Player` 与 `VideoConverter`；对内（`src/`，`mymedia_engine_internal`）以 FFmpeg RAII 轻封装实现时钟、解封装、音视频软解、音频重采样并调度播放线程 |
| `apps/player_qt6` | 零 FFmpeg 依赖；Qt Quick RHI 主线程刷新单帧邮箱，原生显示 YUV420P/NV12，其他格式按需转换。SDL2 回调输出 48 kHz 双声道 S16 PCM |

音视频文件使用解封装、视频解码、音频解码、视频呈现四个线程。以音频回调时钟为主，音频尚未启动或纯视频时使用单调外部时钟。正常结束时排空解码器、重采样器和 PCM 缓冲，主动停止时先取消所有阻塞操作再回收线程。

使用 `mymedia_player_qt6 <media_file> [--max-duration-ms <ms>] [--config-dir <path>]` 播放本地文件。基础验证按键为 `Space`（暂停/恢复）、`Left`/`Right`（前后 Seek）、`R`（从头重播）、`Esc`（退出），也可关闭窗口退出。测试在构建目录下临时调用 `ffmpeg` 生成样片，退出时删除样片。可分别使用 `mingw64-laptop-debug` 和 `mingw64-laptop-static-debug` 运行构建和 CTest。
