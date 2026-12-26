# MyMedia M1 架构设计说明

> 本文档记录 MyMedia M1（最小可播原型）的真实分层架构、运行期线程与数据流，以及屏蔽上层对 FFmpeg 感知的核心数据结构抽象手法。

---

## 1. 全链路架构与数据流图（入口 → Demux → Decode → Sync → Render / Converter）

```mermaid
flowchart TB
    subgraph APP["Layer 3: apps/player_sdl (零 FFmpeg 依赖 · 主线程 + SDL 音频回调线程)"]
        MAIN["main.cpp\n解析参数 / 初始化日志与 SDL\n组装 Player + Renderer + AudioOutput\n事件循环 (SDL_WaitEventTimeout)"]
        VREN["SdlVideoRenderer (实现 engine::IVideoSink)\nonVideoFrame() 写入单槽 Mailbox\nrenderLatest() 主线程上屏"]
        AOUT["SdlAudioOutput (实现 engine::IAudioOutput)\n内部有界 PCM 队列\nSDL 音频回调纯 memcpy 消费"]
    end

    subgraph ENG["Layer 2: libs/engine (对外零 FFmpeg 公开面 · 内部 PRIVATE 链接 FFmpeg)"]
        PUB["公开接口与 DTO (include/mymedia/engine/)\nPlayer (Pimpl) · VideoConverter (Pimpl)\nVideoFrame · AudioFrame · MediaInfo\nIVideoSink · IAudioOutput"]

        subgraph INTERNAL["内部实现 mymedia_engine_internal (src/ · FFmpeg RAII 轻封装 · 无 Pimpl)"]
            PL["engine::Player::Impl (player.cpp)\n总控编排 · 4 工作线程 · 反序停机"]
            DMX["Demuxer (demux 线程)\nav_read_frame -> DemuxPacket (AVPacketPtr)"]
            QVP["m_videoPackets\nBoundedQueue(32)"]
            QAP["m_audioPackets\nBoundedQueue(64)"]

            VDEC["VideoDecoder (decodeVideo 线程)\nopen(const AVStream*) -> 原始 engine::VideoFrame\n(零 swscale，忠实保留原始像素格式)"]
            ADEC["AudioDecoder (decodeAudio 线程)\nopen(const AVStream*, AudioSpec) + SwrContextPtr\n-> 统一 48kHz/2ch/S16 engine::AudioFrame"]

            QVF["m_videoFrames\nBoundedQueue(6)"]
            VPRE["VideoPresent (present 线程)\n查 SyncClockSet 计算 delay\n精准等待 / 严重滞后丢帧"]
            CLK["SyncClockSet (media_clock.h/.cpp)\nAudioClock (主) / ExternalClock (退化)"]
        end

        VCONV["engine::VideoConverter (video_converter.cpp)\n缓存复用 SwsContextPtr\n按需将非原生格式转为 Yuv420p"]
    end

    subgraph BASE["Layer 1: libs/base (纯 C++17 · 零 FFmpeg / 零 SDL)"]
        INFRA["基础工具\nBoundedQueue<T> · Status · Log"]
    end

    MAIN -->|"open / start / stop"| PUB
    MAIN -->|"renderLatest()"| VREN

    PUB --> PL
    PL --> DMX
    DMX -->|"Video DemuxPacket"| QVP
    DMX -->|"Audio DemuxPacket"| QAP

    QVP --> VDEC
    QAP --> ADEC

    VDEC -->|"原始 VideoFrame"| QVF
    QVF --> VPRE
    CLK -.->|"masterTimeSec()"| VPRE

    VPRE -->|"onVideoFrame(VideoFrame)"| VREN
    ADEC -->|"pushFrame(AudioFrame)"| AOUT
    AOUT -.->|"onClockUpdate(audioPts - delay)"| CLK

    VREN -->|"仅当非 Yuv420p/Nv12 时按需调用\nconvert(src, Yuv420p, dst)"| VCONV
    VCONV -->|"返回 Yuv420p VideoFrame"| VREN

    ENG -.->|"PUBLIC 依赖"| BASE
    APP -.->|"仅依赖公开头"| PUB
```

### 视频渲染双路径说明

- **原生直通路径**：当 `VideoFrame::format` 为 `PixelFormat::Yuv420p` 或 `PixelFormat::Nv12` 时，`SdlVideoRenderer::renderLatest()` 直接调用 `SDL_UpdateYUVTexture` / `SDL_UpdateNVTexture` 上传纹理，**不经过 `VideoConverter`**。
- **按需兜底路径**：当遇到 `YUV422P`、`RGB24`、`10-bit` 等渲染器未直通的格式时，由 `SdlVideoRenderer` 按需调用 `engine::VideoConverter::convert()` 转为 `Yuv420p` 后再上传纹理。`VideoDecoder` 始终只负责忠实还原原始解码帧，绝不在解码器内硬编码像素转换。

---

## 2. 如何隔离上层对 FFmpeg 的感知，同时保持引擎内部轻封装

核心思路：**FFmpeg 隔离边界精准划在 `libs/engine` 对外公开面（`include/mymedia/engine/`）**——对外说纯 C++ 领域语言、对内用 FFmpeg RAII 轻封装消除多余样板、用类型擦除管跨 DLL 视频帧生命周期、用 CMake `PRIVATE` 与双 `OBJECT` 测试库在编译期守住边界。

### 2.1 对外纯 C++ 领域模型（`libs/engine/include/mymedia/engine/`）

原 `libs/core` 已合并入 `libs/engine` 的公开头文件（统一位于 `namespace mymedia::engine`），仅暴露跨越 `engine ↔ apps` 边界的最小集合（`VideoFrame`、`AudioFrame`、`MediaInfo`、`IVideoSink`、`IAudioOutput`、`Player`、`VideoConverter`）：

- **时间基消化在引擎出口**：`Demuxer` 与 `VideoDecoder` 在 `libs/engine/src/` 内部就通过 `AVRational` 将时间戳统一换算为秒（`double ptsSec` / `durationSec`），用 `engine::kInvalidPts` 替代 `AV_NOPTS_VALUE`。
- **格式与错误码自有化**：像素格式映射为 `engine::PixelFormat`，音频参数封装为 `engine::AudioSpec`，FFmpeg 负错误码通过 `ffError()` 统一翻译为 `base::Status`。
- **`VideoFrame::valid()` / `AudioFrame::valid()` 内联实现**：保持公开 DTO 头文件自包含，避免内部静态子库与共享库间的导出符号冲突。

### 2.2 `std::shared_ptr<void> owner` 类型擦除（零拷贝 + 跨 DLL 堆安全）

`VideoFrame` 是跨越 `engine → apps` 边界的视频帧载体，采用类型擦除兼顾零拷贝与跨 DLL 内存安全：

```cpp
// libs/engine/src/ffmpeg_utils.h：分配 AVFrame 并绑定 av_frame_free 删除器
inline AVFramePtr makeFrame()
{
    return AVFramePtr{av_frame_alloc(), [](AVFrame* frame) { av_frame_free(&frame); }};
}

// 打包成 engine::VideoFrame：零像素拷贝
out.data[i]     = frame->data[i];      // 直接指向底层平面内存
out.linesize[i] = frame->linesize[i];
out.owner       = frame;               // 隐式向上转型为 std::shared_ptr<void>
```

带来的三重收益：
1. **头文件零泄露**：`libs/engine/include/mymedia/engine/` 公共头文件不出现任何 `AV*` / `Swr*` / `Sws*` 声明。
2. **零像素拷贝**：帧在解码线程 → `BoundedQueue` → `VideoPresent` → `SdlVideoRenderer` 单槽邮箱之间流转，全程只传递轻量平面视图和引用计数。
3. **跨 DLL 内存归属安全**：当 `apps/player_sdl` 渲染完毕析构 `VideoFrame` 时，`std::shared_ptr<void>` 控制块自动回调回 `mymedia_engine.dll` 堆内执行 `av_frame_free`，彻底避免跨 DLL 释放崩溃。

### 2.3 引擎内部 FFmpeg RAII 轻封装（`libs/engine/src/`）

只被 `Player` 内部编排的组件（`Demuxer`、`VideoDecoder`、`AudioDecoder`、`MediaClock`）下沉为 `libs/engine/src/` 内部实现，不再套 Pimpl、不再维护 `MediaPacket` 影子结构或 `DemuxAccess` 友元：

- **强类型 RAII 智能指针**：`ffmpeg_utils.h` 统一提供 `AVFormatContextPtr`、`AVCodecContextPtr`、`AVPacketPtr`、`AVFramePtr`、`SwrContextPtr`、`SwsContextPtr`，零裸 `new`/`delete`。
- **内部流转无类型强转**：`Demuxer` 直接暴露 `videoStream()` / `audioStream()`（`const AVStream*`）与 `readPacket(DemuxPacket&)`（持有 `AVPacketPtr`）；`VideoDecoder` / `AudioDecoder` 直接接收 `const AVStream*` 与 `const AVPacket*`，零拷贝、零 `void*` 强转、零友元。
- **`VideoFrame::nativeFormat`（`int`）**：FFmpeg 支持上百种像素格式，`engine::PixelFormat` 仅枚举常用渲染格式，其余标记为 `PixelFormat::Other` 并在 `nativeFormat` 中保留原始 `AVPixelFormat` 整数值，供 `engine::VideoConverter` 还原真实格式转换。

### 2.4 最小 Pimpl 门面 + 依赖反转 + 编译期双层门禁

- **仅对外门面保留 Pimpl**：只有暴露给上层的 `engine::Player` 和 `engine::VideoConverter` 保留 `std::unique_ptr<Impl> m_impl`，隐藏内部线程、队列与 `SwsContextPtr`。
- **依赖反转**：`libs/engine/include/mymedia/engine/interfaces.h` 定义 `IVideoSink` / `IAudioOutput`，由 `apps/player_sdl` 实现并注入 `engine::Player`，引擎对 SDL2 零依赖。
- **编译期防线**：`libs/engine/CMakeLists.txt` 将内部组件编入静态子库 `mymedia_engine_internal`，对外库 `mymedia_engine` 对 `mymedia_engine_internal` 与 `FFMPEG::*` 均采用 `PRIVATE` 链接；测试层通过 `mymedia_tests_whitebox`（白盒测内部组件）与 `mymedia_tests_public`（公开 API 与前端测试，零 FFmpeg / 零 `src/` 路径）双 `OBJECT` 库汇入 `mymedia_tests`，确保上层一旦误 `#include <libav...>` 或引擎内部头会在编译期立即报错拦截。

---

## 3. 核心源码导航

| 层次 | 关键文件 | 职责 |
| :--- | :--- | :--- |
| `libs/base` | `libs/base/include/mymedia/base/log.h`<br>`libs/base/include/mymedia/base/bounded_queue.h`<br>`libs/base/include/mymedia/base/status.h` | 跨 DLL 共享日志（控制台 + 滚动文件 + 源码位置）、有界队列、统一错误码 |
| `libs/engine`（公开面） | `libs/engine/include/mymedia/engine/media_types.h`<br>`libs/engine/include/mymedia/engine/video_frame.h`<br>`libs/engine/include/mymedia/engine/audio_frame.h`<br>`libs/engine/include/mymedia/engine/interfaces.h`<br>`libs/engine/include/mymedia/engine/video_converter.h`<br>`libs/engine/include/mymedia/engine/player.h` | 零 FFmpeg 公开契约：领域 DTO、零拷贝视频帧、`IVideoSink` / `IAudioOutput` 接口、`VideoConverter`、`Player` |
| `libs/engine`（内部实现） | `libs/engine/src/ffmpeg_utils.h`<br>`libs/engine/src/media_clock.h/.cpp`<br>`libs/engine/src/demuxer.h/.cpp`<br>`libs/engine/src/video_decoder.h/.cpp`<br>`libs/engine/src/audio_decoder.h/.cpp`<br>`libs/engine/src/video_converter.cpp`<br>`libs/engine/src/player.cpp` | FFmpeg RAII 轻封装、内部时钟、解封装、原始视频解码、音频解码重采样、独立格式转换（直接编译进 `mymedia_engine`，并以 `PRIVATE FFMPEG::swscale` 链接）、4 线程管线编排 |
| `apps/player_sdl` | `apps/player_sdl/main.cpp`<br>`apps/player_sdl/sdl_video_renderer.cpp`<br>`apps/player_sdl/sdl_audio_output.cpp` | 主线程事件循环、单槽邮箱与纹理渲染、SDL2 音频回调输出（零 FFmpeg 依赖） |
