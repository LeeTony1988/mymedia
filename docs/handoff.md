# MyMedia 跨会话交接文档（Handoff）

> 更新时间：2026-12-26  
> 当前仓库：`D:\learnspace\git\mymedia`（独立 Git 仓库，`main` 分支，尚未提交初始 commit）  
> 参考目标项目：`D:\learnspace\git\xmediaplayer`（**只读参考，严禁修改**）

---

## 1. 协作铁律（新会话必须先遵守）

1. **架构由用户主导拍板，严禁未经讨论与确认直接写业务代码**：
   - 每个里程碑严格按 **设计讨论（给出职责边界、核心数据结构/接口草案、备选方案与利弊权衡）→ 用户拍板确认 → 分层实现与测试验证 → 阶段复盘** 推进。
   - 用户已有扎实的音视频与 FFmpeg/SDL2 基础，讨论时跳过入门科普，直接从工程模块划分、线程模型、边界隔离与真实权衡切入。
2. **所有规范以仓库内 [AGENTS.md](../AGENTS.md) 与 [.clang-format](../.clang-format) 为准**：
   - 代码中不使用中文字符串字面量（仅注释允许中文；UI 文案走多语言映射）；
   - 现代 C++17，禁止裸 `new` / `delete`，统一使用智能指针；
   - 头文件保护统一 `#ifndef / #define / #endif`（格式 `MYMEDIA_<MODULE>_<FILENAME>_H`），禁止 `#pragma once`；
   - 类成员变量及内部 Pimpl `Impl` 成员统一 `m_` 前缀；公开纯数据 DTO `struct` 字段保持无前缀；
   - 一般情况显式写出类型信息（仅在 `std::make_shared` / `std::make_unique` 或复杂模板类型时用 `auto`），变量与成员初始化统一使用 `{}` 初始化器；
   - `.clang-format`：4 空格缩进、指针与引用靠左（`PointerAlignment: Left`、`ReferenceAlignment: Pointer`），改动后用 `clang-format --dry-run --Werror` 校验；
   - 单元测试严格放在 `tests/`，镜像业务功能目录（省略 `src/` 与 `include/` 壳层），文件名统一 `case_<模块名>.cpp`，跨模块集成测试放 `tests/integration/`；测试通过 `mymedia_tests_whitebox`（底层白盒单测）与 `mymedia_tests_public`（上层公开接口测试，编译期禁止接触 FFmpeg 与 `engine/src/`）双 `OBJECT` 库汇入单可执行目标 `mymedia_tests`。

---

## 2. 本机环境与构建验证命令

- **技术栈**：C++17 / CMake 3.28+ / Ninja Multi-Config / MinGW64 GCC 14.2
- **本机依赖**（已配置在 gitignored 的 `CMakeUserPresets.json` 中）：
  - FFmpeg：`D:/learnspace/FFmpeg/build`（`avformat`/`avcodec`/`avutil`/`swscale`/`swresample`）
  - SDL2：`D:/learnspace/SDL2-2.32.4/installed`
  - spdlog：`D:/learnspace/spdlog/installed`（`cmake/ResolveSpdlog.cmake` 自动兼容 MinGW + MSVC `.lib` 回退 header-only）
  - GoogleTest：`D:/learnspace/googletest-1.17.0/installed_mingw`
  - Qt6（M4 起启用）：`D:/Qt/6.12.1/mingw_64/lib/cmake/Qt6`
  - Boost（M7 可选）：`D:/learnspace/boost_1_87_0/installed`
- **参考测试媒体文件（只读）**：
  - `D:\learnspace\git\xmediaplayer\test\media\online_audio_video_sync_test_1080p.mp4`
- **双模式构建与全量回归命令**（每阶段验收均需通过 DLL + Static 双预设）：
  ```powershell
  # DLL 预设
  cmake --preset mingw64-laptop
  cmake --build --preset mingw64-laptop-debug
  ctest --preset mingw64-laptop-debug --output-on-failure

  # Static 预设
  cmake --preset mingw64-laptop-static
  cmake --build --preset mingw64-laptop-static-debug
  ctest --preset mingw64-laptop-static-debug --output-on-failure
  ```
- **测试运行机制**：
  - 全仓单可执行测试目标 `mymedia_tests`（`tests/main.cpp`）；
  - 直接运行或 VS Code F5（`Debug MyMedia Tests (cases_config.txt)`）直读源码树 `tests/cases_config.txt` 过滤用例，**修改配置无需重新编译**；
  - 命令行传 `--gtest_filter=...` 优先于配置文件，CTest 默认传 `--gtest_filter=*` 跑全量回归。

---

## 3. 已完成进度与已锁定的架构决策（M0 + M1）

详细进度见 [roadmap.md](roadmap.md)，M1 完整架构图与 FFmpeg 隔离说明见 [architecture_m1.md](architecture_m1.md)。

### 已完成状态
- **M0（工程骨架 + VS Code + 测试基建）**：已完成。
  - 已配置 `.vscode/{settings,tasks,launch}.json`（clangd 指向 `build/mingw64-laptop`，MinGW64 GDB 调试配置与 DLL `PATH` 已打通）。
- **M1（最小可播三层原型 + FFmpeg 轻封装重构）**：已完成并通过 DLL / Static 双预设验证（9 个测试套件，40/40 GoogleTest 全部通过，编译期隔离反向探针 28/28 通过，1080p 本地视频播放零丢帧通过）。
- **未提交变更说明**：仓库尚无 commit，用户可自行决定在进入 M2 前先做一次 M0+M1 初始提交。

### 已锁定的核心架构边界（后续阶段必须延续，不可回退）
1. **三层单向无环架构**：`apps/player_sdl` → `libs/engine` → `libs/base`（各对外库均已接入 `generate_export_header`，双模式支持 DLL/Static；原 `libs/core` 已合并入 `libs/engine`，`libs/engine` 内部通过静态子目标 `mymedia_engine_internal` 承载非导出内部组件）。
2. **`libs/base` 日志设计**：在 `mymedia_base` 内部用互斥锁托管唯一 `spdlog::logger` 实例（避免 Windows 多 DLL + header-only `spdlog` 单例分裂），支持控制台 + 按大小滚动文件（`rotating_file_sink_mt`，默认 10MB × 3 份）+ 源码位置（`[%s:%# %!]` 文件名、行号、函数名）+ 线程 ID；`player_sdl` 默认写入 `logs/mymedia.log`，支持 `--log-file <path>`。
3. **FFmpeg 零泄露隔离（边界划在 `engine` 出口）**：
   - `libs/base`、`libs/engine/include/mymedia/engine/` 公共头文件零 FFmpeg / 零 SDL 依赖；`apps/player_sdl` 与 `mymedia_tests_public` 零 FFmpeg 依赖且无 `libs/engine/src/` 包含路径；
   - 对外门面 `engine::Player`、`engine::VideoConverter` 使用 Pimpl；跨越 `engine → apps` 边界的 `engine::VideoFrame` 通过 `std::shared_ptr<void> owner` 实现类型擦除零拷贝与跨 DLL 堆安全释放，通过 `nativeFormat` 保留罕见像素格式信息；
   - 引擎内部组件（`Demuxer`、`VideoDecoder`、`AudioDecoder`、`MediaClock`）下沉至 `libs/engine/src/`，不再套 Pimpl，直接采用 FFmpeg RAII 智能指针轻封装（`AV*Ptr`、`SwrContextPtr`、`SwsContextPtr`）与内部 `DemuxPacket`，解码器直接接收强类型 `const AVStream*` 与 `const AVPacket*`。
4. **测试分层门禁**：
   - 底层组件白盒单测（`tests/libs/engine/case_demux_decode.cpp`、`case_media_clock.cpp`）与基础冒烟（`tests/integration/case_m0_smoke.cpp`）归入 `mymedia_tests_whitebox`；
   - 上层公开接口与前端测试（`tests/libs/engine/case_video_converter.cpp`、`tests/integration/case_player.cpp`、`tests/apps/player_sdl/case_sdl_*.cpp`、`tests/libs/base/case_*.cpp`）归入 `mymedia_tests_public`，在编译期与 `apps/player_sdl` 享受同等零 FFmpeg 隔离约束；两库共同汇入单可执行目标 `mymedia_tests`。
5. **音视频职责分工**：
   - `VideoDecoder` 只忠实输出解码原始帧，**绝不内置 `sws_scale`**；
   - 像素格式适配由渲染层按需调用独立的 `engine::VideoConverter` 完成（`SdlVideoRenderer` 原生直通 `Yuv420p` / `Nv12`，其余格式兜底转换）；
   - `AudioDecoder` 在音频解码线程内完成 `SwrContextPtr` 重采样，统一输出 `48kHz / 2ch / S16` PCM；SDL 音频回调只做字节拷贝与延迟估算时钟更新（零 FFmpeg 调用、零堆分配）；
   - 视频同步采用独立 `VideoPresent` 线程 + `IVideoSink` 单槽最新帧 Mailbox 投递主线程渲染（天然兼容未来 M4 Qt6 VSync 渲染与 M5 多路扩展）。

---

## 4. 下一步立即推进：M2（完整单路点播）讨论清单

> **新会话启动后，先不要写代码！** 请先和用户逐项讨论并拍板以下 M2 架构设计点：

### M2 目标范围
将 M1 从“只能从头播到尾”升级为“**稳定、响应快、不花屏不串音的完整单路点播引擎**”。

### 需与用户讨论拍板的 6 个关键设计问题
1. **播放状态机与暂停/恢复（Pause / Resume）**：
   - `Player` 状态流转（`Idle` / `Opened` / `Playing` / `Paused` / `Stopped` / `Error`）；
   - `MediaClock` 暂停冻结与无跳变恢复（记录冻结时刻，恢复时续接 PTS，绝不出现画面快进或卡死）；
   - 暂停期间 SDL 音频设备是暂停回调（`SDL_PauseAudioDevice(1)`）还是输出静音，各线程（Demux / Decode / Present）如何避免忙等空转。
2. **Seek 架构与代次控制（`StreamEpoch` + 同步刷新屏障）**：
   - 为什么单纯 `av_seek_frame` + `queue.clear()` 必然导致“旧包配新解码状态花屏 / 音频回放残留旧声”？
   - 讨论引入单调递增 `StreamEpoch`（贴在 `DemuxPacket`、`VideoFrame`、`AudioFrame` 和 `MediaClock` 上）以及两阶段刷新屏障（`Demux` 发起 Seek → 清空包/帧队列 & 音频缓冲 → 通知并等待 `VideoDecode` / `AudioDecode` 执行 `avcodec_flush_buffers` & `swr` 重置 → 切新 Epoch 恢复读包）；
   - 讨论 Seek 精度策略：快速关键帧 Seek（`AVSEEK_FLAG_BACKWARD`）还是进一步丢弃目标时间之前的帧做到精准 Seek（Accurate Seek），以及暂停态 Seek 是否需要解码并刷新首帧画面预览。
3. **倍速播放（Playback Speed，如 `0.5x ~ 2.0x`）**：
   - M2 先做简单版还是直接引入保调变速（例如 FFmpeg `atempo` 滤镜 / Sonic / SoundTouch）？
   - 时钟推算公式接入 `speed`（`pts + (now - updatedAt) * speed`）以及变速切换瞬间不跳变。
4. **队列与背压演进（是否升级为 3D 有界队列）**：
   - M1 的 `BoundedQueue<T>` 目前只按条数（`maxItems`）限流；M2 是否保持简单或增加字节上限（`maxBytes`）以适配高码率 4K 与低码率音频差异。
5. **异常与 EOF 后的交互体验**：
   - 播到 EOF 后是停在最后一帧等待用户 Seek / 重播，还是直接退出？（M1 是直接退出；M2 做完整点播时通常支持 EOF 后 Seek 回拖或按空格重播）。
6. **`apps/player_sdl` 交互快捷键与验证方案**：
   - 空格：暂停/恢复；左右方向键：`±5s` Seek；`[` / `]` 或 `-` / `+`：调倍速；`R`：从头重播；窗口标题实时显示播放进度/状态/倍速；
   - 配套单元测试扩展：`case_media_clock.cpp`（暂停无跳变、倍速推算、Epoch 过滤）、`case_bounded_queue.cpp`（清空/Epoch 过滤）、`case_player_control.cpp`（连续高频 Seek、暂停中 Seek、EOF 后 Seek、倍速切换回归）。

---

## 5. 后续长期路线预览（M3 ~ M7）

| 阶段 | 核心内容 |
| :--- | :--- |
| **M3：音频后端独立与边界加固** | 提炼 `libs/backends/audio_sdl`（实现 `IAudioDevice`），补齐编译期头文件隔离门禁测试与 DLL 导出检查 |
| **M4：Qt6 QML / RHI 与硬解** | 启用 `MYMEDIA_BUILD_QT6_PLAYER`，Qt6 Quick `QQuickRhiItem` + YUV420P/NV12 着色器、Windows D3D11VA 硬解零拷贝与软解自动回退、字幕支持 |
| **M5：多路播放与实时安全混音** | 多实例会话、1/4/9/16 分屏 VSync 调度、无锁 RT-Safe 音频路由器（焦点出声 / 混音 / Solo / 淡入淡出防爆音） |
| **M6：网络流与直播生态** | `IMediaSource` 抽象、网络超时/取消/断线重连、`SourceManager` 同源单飞、`LiveStreamHub` 1→N GOP 扇出与慢消费者隔离、无转码直录 |
| **M7：自研协议（可选）** | Boost.Asio RTMP 客户端与本地服务端、协议源工厂动态切换 |

---

## 6. 建议的新会话开场白（直接复制即可）

> 请先阅读 `D:\learnspace\git\mymedia\AGENTS.md`、`D:\learnspace\git\mymedia\docs\handoff.md` 和 `D:\learnspace\git\mymedia\docs\architecture_m1.md`，熟悉当前 M1 状态、架构边界与协作规则（先讨论确认再编码）。接下来我们开始讨论 **M2（完整单路点播）** 的架构设计。
