# MyMedia 高并发多路调度架构设计文档（32–64+ 路视频墙引擎）

> **状态横幅**：本文档已由 [architecture_concurrency_refactor.md](architecture_concurrency_refactor.md) 取代并归档，仅保留作历史背景参考。

> 状态：架构设计评审稿（待拍板后按阶段 A → B → C 推进实施）  
> 前置基线：[roadmap.md](roadmap.md)、[architecture_m1.md](architecture_m1.md)、[architecture_m2.md](architecture_m2.md)、[architecture_qt6_ui.md](architecture_qt6_ui.md)、[AGENTS.md](../AGENTS.md)  
> 适用范围：`libs/base`、`libs/engine`、`libs/backends/audio_sdl`、`libs/protocol`（阶段 C）、`apps/player_qt6` 及对应 `tests/`

---

## 1. 设计目标、规模边界与架构红线

### 1.1 目标规模与定位
本架构面向 **32–64+ 路高密度视频墙与监控流并发播放**（同时向下无缝覆盖 1/4/9/16 分屏与单路点播），彻底突破 M1–M3 单路 4 线程模型的线性线程扩展瓶颈。核心目标如下：
- **OS 活跃线程核数级封顶**：在 16 核机器并发运行 64 路视频时，进程总活跃工作线程稳定控制在 **~19–27 个**（约 CPU 核数级），避免 `4 × N = 256+` 线程引发的上下文切换与缓存抖动。
- **彻底异步 Push-Only 演进**：全链路不保留每路常驻阻塞线程；网络直播走 Boost.Asio 非阻塞 Reactor + 纯自研无栈协议解析，本地点播文件走极小批量 File-Demux 短池。
- **过载可控、焦点优先**：64 路满载或算力不足时绝不雪崩 OOM 或全盘卡顿；通过双域解码池、优先级调度与滞回阶梯降载，优先保障焦点/大画面全帧率丝滑，小宫格平滑降帧巡检。
- **纯净多路内核 + 薄单路封装**：在 `libs/engine` 中以全新的 `EngineRuntime` + `PlaybackSession` 作为唯一内核，不背负旧 4 线程 `PlayerPipeline` 与阻塞式 `ControlBarrier` 历史包袱；单路 `Player` 作为顶层极薄门面在其上重新封装。

### 1.2 必须坚守的工程红线
1. **严格单向无环分层**：`apps/*` → `libs/engine` / `libs/protocol` / `libs/backends/*` → `libs/base`；`libs/engine` 与 `libs/protocol` 彼此零编译依赖，通过纯 C++17 `IMediaSource` 契约解耦。
2. **第三方依赖零泄露**：FFmpeg、Boost.Asio、SDL2、D3D11/DXGI 一律 `PRIVATE` 链接并 Pimpl 隐藏，绝不出现在 `libs/*/include/` 公共头文件中，保持 DLL / Static 双预设构建通过。
3. **跨 DLL 内存归属安全**：跨模块传递的 `MediaPacket`、`VideoFrame`、`GpuVideoFrame` 均通过带自定义 deleter 的 `std::shared_ptr` 管理底层缓冲区，确保“谁分配、谁在自身模块堆内释放”。
4. **编码与测试规范**：严格遵循 [AGENTS.md](../AGENTS.md)（零裸 `new`/`delete`、`#ifndef MYMEDIA_<MODULE>_<FILENAME>_H` 头文件保护、类成员 `m_` 前缀、纯 DTO 无前缀、`{}` 初始化、显式类型声明、`kPascalCase` 具名 `constexpr` 常量、零代码中文字面量、测试目录镜像对应业务模块）。

---

## 2. 主流开源播放器与参考实现横向对比

下表对比以 **16 核 CPU / 32 GB RAM 运行 64 路视频** 为基准的典型并发架构取舍：

| 参考体系 / 架构路线 | 64 路 OS 线程数 | 核心机制 | 优势 | 64 路场景下的短板 / 借鉴点 |
| :--- | :--- | :--- | :--- | :--- |
| **FFplay / mpv / VLC**（单路桌面播放器） | `>300`（多实例堆叠） | 每实例独立 Demux / Decode / VO / Audio 线程 + FFmpeg 内部帧级多线程 | 单路交互体验极致、代码直白 | 多实例直接堆叠易触发 `N × codec_threads` 线程爆炸、多音频设备竞争与无全局算力协同 |
| **`xmediaplayer`**（1–16 路参考实现） | `~256+`（64×4 管线线程） | 每路独占 4 线程 + 分级 `thread_count` + 硬解预算（8 路）+ `IoReclaimPool` + 三端收敛（`LiveStreamHub` / `AudioRouter` / `VsyncScheduler`） | 1–16 路性价比极高、故障域彻底隔离、零跨路调度抖动 | 64 路下 256 个常驻线程调度抖动明显、无法做“焦点优先 + 小格降载”的全局协同；但其**分级线程、硬解预算、单 Strand Hub、RT-Safe 混音与 VSync 收敛**极具复用价值 |
| **GStreamer**（共享任务池模式） | 可收敛至核数级（计算段） | `GstSharedTaskPool` 共享执行池 + 无栈 Push 解析器（`flvdemux` / `tsdemux` / `rtph264depay`） | 解析器无栈推送、计算池有界 | 阻塞拉取源若不隔离仍存在队头阻塞风险 |
| **ZLMediaKit / SRS / Chromium Viz / 商业 VMS（iVMS / Nx Witness）** | **~20–30 线程** | 非阻塞 Reactor + 协议原生 Push + 双域/优先级解码池 + VSync Pull 批量合成 + 双码流/降帧保活 | **高密度视频墙工业标准**：线程恒定、过载不雪崩、内存可预测 | 需自研协议解析与无阻塞状态机控制面；**本架构核心对齐此路线** |

---

## 3. 核心架构决策记录（ADR）

| 编号 | 决策主题 | 最终拍板方案 | 关键权衡与淘汰原因 |
| :--- | :--- | :--- | :--- |
| **ADR-HC-01** | 目标并发规模 | 面向 **32–64+ 路** 高密度视频墙，同时向下兼容 1/4/9/16 分屏与单路点播 | 若按 16 路封顶可沿用会话独占 4 线程；上探 64 路必须从根上将活跃线程收敛到核数级并引入全局算力治理。 |
| **ADR-HC-02** | 核心并发拓扑 | **彻底异步 Push-Only + 零阻塞计算**：网络 Reactor + 本地 File-Demux 短池 + 双域 Decode 池（Per-Session Strand）+ VSync Pull（0 Present 线程）+ 单一 RT-Safe 音频回调 | 相比 64×4 独占线程削减 ~90% 线程数；消除 64 个休眠 Present 线程与 ~63 个静音 Audio 线程。 |
| **ADR-HC-03** | Demux 0-阻塞落地 | **协议原生 Push（直播） + 2–4 线程批量 File-Demux 短池（本地 MP4/MKV）** | FFmpeg `AVIOContext::read_packet` 返回 `AVERROR(EAGAIN)` 会破坏多种 `libavformat` 解封装器内部状态；有栈协程（Boost.Context）存在深调用栈溢出与 MinGW64 GCC SEH 异常展开风险，且开源界高并发项目几乎全部采用协议原生 Push。 |
| **ADR-HC-04** | 协议层技术边界 | 阶段 C 建设**纯自研极简 `libs/protocol`**（仅依赖 Boost.Asio），参考 ZLMediaKit / SRS / `xmediaplayer` 状态机设计，**不引入第三方协议代码库** | 保持依赖链极简、编译可控且与 CMake/DLL 边界完全一致；所有协议通过 `IMediaSource` 与引擎隔离。 |
| **ADR-HC-05** | Decode 池隔离与防饥饿 | **双域分离池**：HW 轻量提交池（2–4 线程）与 SW 计算优先级池（`max(2, cores-2)` 线程）物理隔离；每路绑定串行 `DecodeStrand`，**单帧量子让出** + High/Normal/Low 优先级 + 老化防饥饿 | 防止 16 路耗时软解（2–8 ms/帧）占满池线程后堵死轻量硬解提交（~0.3 ms/帧）导致 GPU 空转；单帧让出杜绝单路长队列垄断。 |
| **ADR-HC-06** | 共享池控制面同步 | **无阻塞代次围栏（Non-Blocking Epoch Fence）**，彻底废弃旧阻塞式 `ControlBarrier` | 共享线程池内绝对禁止工作线程阻塞在 `std::condition_variable` 上，否则多路并发 Seek/重连会直接耗尽池线程导致死锁。 |
| **ADR-HC-07** | 统一呈现与节拍驱动 | **0 Present 线程**：每路保留极小 PTS 帧环，引擎暴露 `pollDueFrame(nowSec)` 时钟裁决接口；UI 侧由唯一 Qt6 `VsyncScheduler` 在 VSync 统一拉取全部可见窗格，无头压测由测试侧单循环驱动 | 屏幕物理刷新仅 60Hz（16.67ms），无需每路独立睡眠定时器；纯拉取接口同时兼顾 Qt6 零多余唤醒与无头精准测试。 |
| **ADR-HC-08** | 64 路音频策略 | **按需起解（Audible 驱动）**：`FocusOnly` 下非出声路跳过音频解码与重采样、视频切外部时钟；切焦点/开 `MixAll` 时动态起解，跳过早于当前视频时钟的旧包追齐 + 10ms 淡入防爆音 + 平滑过渡至 `AudioClock` | 避免 63 路静音窗格空耗音频解码与重采样 CPU/内存；快速追齐与淡入兼顾切换顺滑与无爆音。 |
| **ADR-HC-09** | 过载降载与资源红线 | **双指标滞回阶梯降载**（SW 排队延迟 + 单路时钟滞后 + 全局内存水位，500ms 进入 / 2–3s 恢复冷却，`Full → NonRef → NonKey → Suspended`）+ **隐身释放 / 放大 IDR 顺势升硬解** + 分档队列预算 + 主/子码流切换钩子 | 滞回防抖杜绝画质频繁震荡；普通单击切焦点不重建硬解避免黑屏；64 路收紧帧队列至 2 帧、包队列 1–2 MiB 严守内存红线。 |
| **ADR-HC-10** | 引擎纯净度与单路兼容 | 废弃旧 `PlayerPipeline` 与 `ControlBarrier`，直接建立纯净的 `EngineRuntime` + `PlaybackSession`；在此之上重新封装极薄的单路 `Player` 门面 | 避免新旧两套管线并行维护腐化代码，同时保留简洁单路调用体验。 |

---

## 4. 全景架构与定量预算账本

### 4.1 整体分层与并发数据流图

```mermaid
flowchart TB
    subgraph L3["Layer 3: 应用与展示层 (apps/player_qt6 / headless bench)"]
        VSYNC["VsyncScheduler (UI 主线程 / 渲染线程)\n每 16.67ms VSync 遍历可见窗格\n调用 pollDueFrame(nowSec) 批量上屏"]
        CTRL["MultiPaneController / 薄单路 Player 门面\n布局 1/4/9/16/64 · 焦点与可见性 · 音频路由控制"]
    end

    subgraph L2_PROTO["Layer 2B: 纯自研极简协议层 (libs/protocol · 仅 Boost.Asio · 阶段 C)"]
        REACTOR["IoContextPool (2-4 线程)\n非阻塞 Socket 收包 + 无栈协议解析\nRTMP / HTTP-FLV / RTSP / MPEG-TS"]
    end

    subgraph L2_ENG["Layer 2A: 纯净高并发媒体引擎 (libs/engine · PRIVATE FFmpeg)"]
        SM["SourceManager (Single-Flight 单飞去重)\n本地/VOD 私有源 · 直播挂接 Hub"]
        HUB["LiveStreamHub (单 Strand Actor)\nGOP 缓存 · 1->N 扇出 · 慢消费者隔离"]
        FDEMUX["FileDemuxPool (2-4 线程)\n本地 MP4/MKV 批量短读 (4-8 包/次让出)"]

        subgraph RUNTIME["EngineRuntime (全局调度与资源治理中心)"]
            GOV["ResourceGovernor (全局治理器)\n滞回阶梯降载 · 全局内存软硬水位\nD3D11VA 硬解预算 (8-12 路) · 线程分级"]
            HWPOOL["HW Decode Submit Pool (2-4 线程)\nD3D11VA 轻量提交/取帧 · 表面池租约"]
            SWPOOL["SW Decode Compute Pool (cores-2 线程)\nHigh/Normal/Low 优先级 + Aging 防饥饿"]
            AROUTER["AudioRouter (16/可配槽 SPSC 无锁环)\n10ms 淡入 · sqrt(N) Headroom · 峰值限幅"]
        end

        subgraph SESS["PlaybackSession x N (纯无阻塞状态机 · 0 常驻线程)"]
            PKTQ["3D 非阻塞有界包队列\n按路数分档 (Items / Bytes / DurUs)\nEpoch 过滤 + 直播 DropToIDR"]
            STRAND["DecodeStrand (原子无锁串行令牌)\n保护 AVCodecContext · 单帧量子让出\n串行执行高优 FlushCommand (Epoch Fence)"]
            FRING["极小 PTS 帧环 (2-6 帧)\nVideoFrame / GpuVideoFrame Lease"]
            CLK["SessionClockSet (每路私有)\nAudioClock / ExternalClock 平滑衔接"]
            ADEC["按需 AudioDecode 状态机\nDormant / WarmingUp / Active"]
        end
    end

    subgraph L2_AUD["Layer 2C: 音频后端 (libs/backends/audio_sdl · PRIVATE SDL2)"]
        SDL["SdlAudioDevice (1 高实时回调线程)\n48kHz / 2ch / S16 · 零锁/零分配/零日志"]
    end

    REACTOR -->|"Push MediaPacket (0 阻塞线程)"| SM
    SM -->|"同源直播"| HUB
    SM -->|"本地点播"| FDEMUX
    HUB -->|"1->N Push"| PKTQ
    FDEMUX -->|"批量 Push"| PKTQ

    PKTQ -->|"激活 Strand"| STRAND
    STRAND -->|"硬解路由"| HWPOOL
    STRAND -->|"软解路由"| SWPOOL
    GOV -.->|"降载档位 / 硬解配额 / 水位"| STRAND
    GOV -.->|"负载反馈"| SWPOOL

    STRAND -->|"写入解码帧"| FRING
    STRAND -.->|"仅出声路激活"| ADEC
    ADEC -->|"无锁 SPSC Push"| AROUTER
    AROUTER -->|"PCM 拉取 + 时钟快照"| SDL
    SDL -.->|"平滑更新 AudioClock"| CLK

    VSYNC -->|"pollDueFrame(nowSec)"| FRING
    CLK -.->|"主时钟裁决"| FRING
    CTRL -->|"焦点 / 可见性 / Seek / 模式"| SESS
```

### 4.2 多档位并发资源与内存定量预算表（以 16 核 / 32 GB RAM / 1080p30 基准）

> 说明：以下预算用于指导 `ResourceGovernor` 的默认分档常量（`kPascalCase` `constexpr`），所有阈值均支持运行时按机器核数与显存上限动态覆盖。

| 并发档位 | 活跃总线程（不含 UI） | FFmpeg `thread_count` | D3D11VA 硬解配额 | 每路视频包队列上限 | 每路视频帧环深度 | 默认解码档位策略 | 预估工作集内存（目标红线） |
| :--- | :---: | :---: | :---: | :---: | :---: | :--- | :--- |
| **1 路**（单屏点播/直播） | ~8–10（按需休眠） | HW=1 / SW=4 | 1 | 128 包 / 16 MiB / 3.0s | 6 帧 | 全帧率 `Full` | ~180–300 MiB |
| **4 路**（2×2 分屏） | ~12–16 | HW=1 / SW=2 | 4 | 96 包 / 8 MiB / 2.5s | 4 帧 | 全帧率 `Full` | ~380–550 MiB |
| **9 路**（3×3 分屏） | ~18–22 | HW=1 / SW=1 | 8（第 9 路软解） | 64 包 / 4 MiB / 2.0s | 3 帧 | 全帧率 `Full`，超载自动降档 | ~550–800 MiB |
| **16 路**（4×4 分屏） | ~19–25 | HW=1 / SW=1 | 8–12 | 48 包 / 2 MiB / 1.5s | 3 帧 | 焦点 `Full`，其余按算力动态滞回 | ~850 MiB–1.2 GiB |
| **32 路**（高密视频墙） | **~19–27** | HW=1 / SW=1 | 8–12 | 32 包 / 1.5 MiB / 1.0s | 2 帧 | 焦点 `Full`，小格优先子码流或 `DropNonRef` | ~1.2–1.7 GiB（软水位 1.8 GiB） |
| **64 路**（极限视频墙） | **~19–27** | HW=1 / SW=1 | 8–12 | 24 包 / 1.0 MiB / 0.8s | **2 帧** | 焦点 `Full`，小格默认子码流或滞回至 `KeyFrameOnly`；隐藏路 `Suspended` | **≤ 2.2 GiB（硬水位 2.5 GiB）** |

> [!IMPORTANT]
> **64 路内存账本校验**：
> - 若按单路 1080p NV12 帧 ~3.1 MiB 估算：64 路 × 2 帧帧环 ≈ 400 MiB；64 路 × 1 MiB 压缩包队列 ≈ 64 MiB；12 路硬解表面池（每路 24 张表面 ≈ 75 MiB）≈ 900 MiB（核显走共享内存，独显走 VRAM）；52 路软解上下文（DPB 最小化 + `thread_count=1` 省去多帧拷贝缓冲，约 10–15 MiB/路）≈ 600–780 MiB；合计约 **1.9–2.1 GiB**，完全可控。若小格拉取 480p/360p 子码流，总内存可进一步骤降至 **< 800 MiB**。

---

## 5. 核心子系统详细设计

### 5.1 统一数据源与 0-阻塞解封装层

#### 5.1.1 不可变压缩包 `MediaPacket`（跨 DLL 零拷贝安全）
- `MediaPacket` 定义在 `libs/engine/include/mymedia/engine/media_packet.h`（零 FFmpeg 头）。
- 通过 `std::shared_ptr<const void> owner` 绑定底层释放器（本地 FFmpeg 源持有 `AVPacket` 引用计数；自研协议源持有字节块），`data` / `size` 为只读视图，支持 1→N `LiveStreamHub` 零拷贝扇出。
- 携带精确元数据：`mediaType`、`streamEpoch`、`configEpoch`、`ptsSec`、`dtsSec`、`durationSec`、`byteCharge`、`isKeyFrame`、`isDiscardable`（非参考帧标记，便于软件/协议侧前置丢 B 帧）。

#### 5.1.2 `IMediaSource` 双模抽象与主/子码流钩子
```cpp
#ifndef MYMEDIA_ENGINE_MEDIA_SOURCE_H
#define MYMEDIA_ENGINE_MEDIA_SOURCE_H

#include <mymedia/base/status.h>
#include <mymedia/engine/media_packet.h>
#include <mymedia/engine/media_types.h>
#include <cstdint>
#include <functional>
#include <string>

namespace mymedia::engine
{
enum class SourceDeliveryMode
{
    PushAsync,  // 网络原生协议源 / LiveStreamHub：异步事件回调推包，0 阻塞线程
    PullBatch   // 本地文件源：由 FileDemuxPool 按批次非阻塞式短读
};

enum class StreamProfile
{
    Primary,    // 主码流（高清 / 放大态）
    SubStream   // 子码流（低清 / 多宫格巡检态）
};

struct SourceCapabilities
{
    SourceDeliveryMode deliveryMode{SourceDeliveryMode::PullBatch};
    bool isLive{false};
    bool seekable{false};
    bool supportsSubStream{false};
    double durationSec{0.0};
};

class IMediaPacketSink
{
public:
    virtual ~IMediaPacketSink() = default;
    // 必须非阻塞、无锁或极短自旋/轻锁，返回建议背压水位状态
    virtual bool onPacket(MediaPacket packet) noexcept = 0;
    virtual void onConfigTransition(const MediaInfo& newInfo, uint64_t newConfigEpoch) noexcept = 0;
    virtual void onEndOfStream(StreamEpoch epoch) noexcept = 0;
    virtual void onSourceError(const base::Status& error, StreamEpoch epoch) noexcept = 0;
};

class IMediaSource
{
public:
    virtual ~IMediaSource() = default;
    virtual SourceCapabilities capabilities() const noexcept = 0;
    virtual MediaInfo mediaInfo() const = 0;

    // Push 模式绑定回调并激活收流；Pull 模式仅绑定接收器并挂入 FileDemuxPool
    virtual base::Status attachSink(IMediaPacketSink* sink, StreamEpoch initialEpoch) = 0;
    virtual void detachSink() noexcept = 0;

    // PullBatch 源专用：在 FileDemuxPool 线程中单次最多读 maxPackets 个包并立即返回
    virtual base::Status pullBatch(std::size_t maxPackets, StreamEpoch epoch, bool& reachedEof) = 0;

    // 异步非阻塞 Seek（仅 seekable 源有效）
    virtual base::Status requestSeek(double targetSec, SeekMode mode, StreamEpoch newEpoch) = 0;

    // 主/子码流切换预留钩子（不支持时返回 Unsupported，上层降级为引擎阶梯降载）
    virtual base::Status switchProfile(StreamProfile profile, StreamEpoch newEpoch) = 0;

    // 供 Pull 源背压恢复唤醒或 Push 源取消
    virtual void setDemandActive(bool active) noexcept = 0;
    virtual void cancel() noexcept = 0;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_MEDIA_SOURCE_H
```

#### 5.1.3 本地 `FileDemuxPool`（消除 64 路本地文件的 64 个 Demux 线程）
- **线程数**：固定 `kFileDemuxWorkerCount = 2`（可配 2–4 线程）。
- **调度模型**：每路本地文件源挂载一个轻量的 `DemuxStrand`；当本路视频或音频包队列水位低于低水位阈值（如 50% 容量）时，触发 `setDemandActive(true)` 将该源入队到 `FileDemuxPool` 的就绪队列。
- **批量让出**：worker 取出源后调用 `pullBatch(kFileDemuxBatchSize = 6, epoch, eof)`——读 6 个压缩包（本地磁盘/页缓存通常耗时 `< 0.3 ms`）即立刻退出让出线程；若仍未达到高水位则重新排到队尾；若达到高水位则置为休眠态，等待 `DecodeStrand` 消费包后触发水位下降再唤醒。
- **Seek 执行**：本地文件 `av_seek_frame` 作为高优任务投递到同一 `DemuxStrand` 中串行执行，天然与 `pullBatch` 互斥，无需额外锁，也不阻塞 `DecodePool`。

#### 5.1.4 纯自研 `libs/protocol` 与 `SourceManager` / `LiveStreamHub`（阶段 C）
- **纯自研极简协议栈**：独立目录 `libs/protocol/`，**仅依赖 Boost.Asio**，严禁引入第三方协议代码库；状态机设计吸收 ZLMediaKit / SRS / [xmediaplayer/libs/protocol](file:///D:/learnspace/git/xmediaplayer/libs/protocol) 的成熟实践：
  - `IoContextPool`（2–4 线程）统一托管全部 TCP/UDP 异步读写；
  - 无栈流式解析器（RTMP Chunk/AMF0/FLV、HTTP-FLV、RTSP Interleaved RTP/H264/H265/AAC、MPEG-TS 188B）在 I/O 回调中直接组装不可变 `MediaPacket` 推送下游；
  - 内置每连接有界发送/接收缓冲、心跳超时、指数退避断线重连与凭据脱敏。
- **`SourceManager` 单飞去重 + `LiveStreamHub` 1→N 扇出**：
  - 同一 URL 的多路直播并发打开经 `SourceManager` Single-Flight 合并为 **1 条上游连接**；
  - `LiveStreamHub` 采用单 Strand Actor（直接跑在共享 Strand 上，不额外常驻专用线程）维护最新 `ConfigEpoch` 与严格有界的 GOP 关键帧快照（`kMaxGopBytes` / `kMaxGopPackets`），新订阅者秒开首帧；
  - 慢消费者严格隔离：普通预览路满队列时触发 `DropToNextKeyFrame`（丢弃至下个 IDR），录制路触发 `ErrorAndDetach`，绝不反压上游直播源和其他正常窗格。

---

### 5.2 双域解码调度器（`DecodeScheduler`）与 `DecodeStrand`

#### 5.2.1 物理双域隔离
- **HW 提交域（`HardwareSubmitPool`）**：默认 `kHwSubmitWorkerCount = 2`（可配 2–4 线程）。仅执行 `D3D11VA` 的 `avcodec_send_packet` / `avcodec_receive_frame` 与纹理租约封装，CPU 占用极短（~0.2–0.5 ms），通过独立队列与软解隔离，保证硬件解码引擎满吞吐且不因软解满载产生尾延迟。
- **SW 计算域（`SoftwareComputePool`）**：默认 `max(2, hardware_concurrency - 2)` 线程。执行 CPU 软解与按需音频解码/重采样。

#### 5.2.2 Per-Session `DecodeStrand`（无锁入队去重 + 绝对串行）
每个 `PlaybackSession` 拥有独立的 `DecodeStrand` 实例，保护其私有的 `VideoDecoder`（`AVCodecContext`）与 `AudioDecoder`：
- 内部原子状态机 `m_strandState` 仅包含 4 个位/状态：`Idle`、`Queued`、`Running`、`RunningAndRescheduled`。
- **关键不变量**：任意时刻，同一路会话的 `DecodeStrand` **最多只有 1 个 worker 在执行**，且在调度队列中**最多只出现 1 次**（避免 1000 个数据包到来时往调度队列塞 1000 个冗余任务）。
- **单帧量子规则（Single-Frame Quantum）**：
  1. Worker 弹出一个 `DecodeStrand` 后，优先处理挂起的高优控制命令（如 `FlushCommand` / `ReconfigureCommand` / `UpgradeHwCommand`）；
  2. 否则最多解码 **1 帧视频**（或处理完最多 `kMaxAudioPacketsPerQuantum = 4` 个音频包，且总耗时受 `kDecodeQuantumBudgetUs = 2000` 软限制）；
  3. 解出帧写入本路 PTS 帧环后，检查是否仍有待解包且下游未满；若是，**立即释放 worker** 并按当前优先级重新入队。

#### 5.2.3 优先级调度与老化防饥饿（Aging）
SW 计算域维护 3 级调度队列：
- **`DecodePriority::High`**：当前焦点路、双击放大路、带高优控制命令（`FlushCommand`）的 Strand；
- **`DecodePriority::Normal`**：其他可见常规宫格路；
- **`DecodePriority::Low`**：已进入降载状态（`DropNonRef` / `KeyFrameOnly`）的小宫格路。
- **防饥饿机制**：采用加权配额调度（如每轮权重 `High : Normal : Low = 4 : 2 : 1`）并叠加等待时长老化（`waitMs >= kAgingPromoteThresholdMs(60ms)` 自动临时提一级），确保焦点路 30/60 fps 丝滑的同时，低优小宫格绝不会被彻底饿死。

#### 5.2.4 异步数据流与单帧量子执行时序图

```mermaid
sequenceDiagram
    participant Src as IMediaSource (Push / FileDemuxPool)
    participant Q as PacketQueue (3D 非阻塞)
    participant Strand as DecodeStrand (Per-Session)
    participant Pool as DecodeScheduler (HW / SW 域)
    participant Ring as FrameRing (2-6 帧)
    participant VSync as VsyncScheduler (UI / Headless)

    Src->>Q: tryPush(packet, epoch)
    Note over Q: 检查 epoch 与 3D 水位<br/>直播满队触发 DropToIDR
    Q->>Strand: notifyWorkAvailable()
    Note over Strand: 原子 CAS Idle -> Queued<br/>(重复通知合并为 0 开销)
    Strand->>Pool: enqueue(strand, domain, priority)

    Pool->>Strand: worker 取出并执行 runQuantum()
    Note over Strand: 1. 优先执行高优 FlushCommand<br/>2. 最多解码 1 帧即退出
    Strand->>Q: tryPop(packet)
    Strand->>Ring: pushFrame(frame, epoch)
    Note over Strand: 若仍有包且帧环未满 -> 重新入队让出 worker

    VSync->>Ring: pollDueFrame(nowSec)
    Note over Ring: 按 SessionClock 跳过过期帧<br/>返回最新到期帧并释放旧租约
    Ring-->>VSync: VideoFrame / GpuVideoFrame
```

---

### 5.3 无阻塞控制面（Non-Blocking Epoch Fence）

#### 5.3.1 为什么废弃阻塞式 `ControlBarrier`
在 M2 的单路 4 线程模型中，[control_barrier.h](file:///C:/Users/29155/orca/workspaces/mymedia/barramundi/libs/engine/src/control_barrier.h) 让 `VideoDecode` / `AudioDecode` / `VideoPresent` 阻塞在 `std::condition_variable` 上等待 `Demux` 协调。在共享线程池中这是致命反模式：
- 若 16 路并发执行 Seek 或重连并阻塞在 `Barrier::wait()`，16 个 worker 线程会立刻被全部占满，导致负责发 `ACK` 或 `Resume` 的任务永远排不上队，**触发全局死锁**。

#### 5.3.2 无阻塞代次围栏工作协议
所有控制事件（Seek、断线重连、流分辨率/参数变化 `ConfigTransition`、主/子码流切换）统一走 **Non-Blocking Epoch Fence**：
1. **原子晋升代次**：控制入口（UI/业务线程）无锁原子递增 `StreamEpoch newEpoch = m_activeEpoch.fetch_add(1) + 1`，支持高频拖拽 **Latest-wins** 直接覆盖尚未执行的 `m_pendingSeek`。
2. **立即截断旧流**：
   - 非阻塞 `PacketQueue` 与 `FrameRing` 原子更新 `m_minEpoch = newEpoch`，立刻清空旧包/旧帧（极短轻锁，绝不等待条件变量）；
   - 若已挂接音频，向 `AudioRouter` 原子调用 `advanceMinStreamEpoch(trackId, newEpoch)`，SDL 回调线程自行静默丢弃旧代次 PCM，零锁无卡顿。
3. **高优串行 Flush**：向本路 `DecodeStrand` 挂入 `FlushCommand{newEpoch, targetSec, mode, configUpdate}` 并以 `DecodePriority::High` 唤醒 Strand。
   - 若该路恰好有 1 帧在途解码，最多等待该单帧在 `<= 2ms` 内自然结束，紧接着 Strand 串行执行 `avcodec_flush_buffers()`（或参数变更时重建解码器）、重置精确 Seek 预卷目标 `m_seekPrerollTargetSec`，**全程 0 阻塞等待**。
4. **通知源切换并恢复供包**：向 `IMediaSource` 发起异步 `requestSeek(targetSec, mode, newEpoch)` 或 `switchProfile(...)`；旧代次在途包到达 `onPacket` 时因 `packet.epoch < m_activeEpoch` 被无条件静默丢弃。
5. **异步完成与暂停预览**：
   - `Paused` / `EndOfFile` 态 Seek 时，首个满足 `pts >= targetSec` 的帧进入 `FrameRing` 后标记 `m_hasSeekPreviewFrame = true`，下一帧 VSync 立即上屏并回落暂停，同时触发 `PlayerEventType::SeekCompleted`。

#### 5.3.3 安全销毁（零自 Join 与零悬空回调）
- 调用 `PlaybackSession::close()` 时：
  1. 原子置 `m_closing = true` 并调用 `m_source->detachSink()` 与 `cancel()`；
  2. 将 `DecodeStrand` 状态切为 `Closing`；若当前无 worker 在运行则立即同步释放解码器与队列；若恰好有 1 个 worker 正在执行单帧量子，则由外部控制线程短暂等待单个 `m_inFlightEnded` 原子事件（上限 1 帧耗时，通常数毫秒）或采用异步回收回调，**绝不允许 worker 线程自身调用阻塞销毁**，彻底杜绝自 join 与死锁。

---

### 5.4 统一呈现（`pollDueFrame`）与时钟同步

#### 5.4.1 极小 PTS 帧环与 `pollDueFrame(nowSec)` 裁决算法
每路 `PlaybackSession` 取消独立 `VideoPresent` 线程，改为维护极小容量的有序 PTS 帧环（`FrameRing`，1 路 6 帧 → 64 路仅 **2 帧**）。引擎暴露纯 C++17 拉取接口：

```cpp
enum class FramePollResult
{
    NoChange,       // 尚未到下一帧时间，或已暂停且无新预览帧，保持当前显示帧
    FrameReady,     // 输出新到期帧（可能已内部跳过若干过期帧）
    EndOfStream     // 队列与解码器已排空，保持末帧
};

struct PolledVideoFrame
{
    FramePollResult result{FramePollResult::NoChange};
    VideoFrame frame{};              // 阶段 B 扩展可携带 GpuVideoFrame 租约
    uint64_t droppedInPoll{0};       // 本次拉取内部丢弃的过期帧数
    double masterClockSec{kInvalidPts};
};
```

单次 `pollDueFrame(double steadyNowSec)` 裁决逻辑（耗时微秒级，绝不睡眠）：
1. 若处于 `Paused` 且无 `m_hasSeekPreviewFrame`，直接返回 `NoChange`；
2. 计算本路主时钟 `double masterSec = m_clocks.masterTimeSec(steadyNowSec)`；
3. 检查帧环队首 `front`：
   - 若 `front.ptsSec > masterSec + kPresentEarlyToleranceSec`（尚未到展示时刻），返回 `NoChange`；
   - 否则循环弹出所有满足 `next.ptsSec <= masterSec` 的帧，保留**最新一帧**作为输出帧，中间被跳过的帧立刻释放回内存/GPU 表面池并累加 `droppedInPoll`；
   - 若唯一队首已严重滞后（`masterSec - front.ptsSec > kVideoDropLateThresholdSec`）且后续有新帧，继续跳过追齐；若仅剩 1 帧则照常展示避免画面定格；
4. 消费出帧后若帧环水位下降，触发 `DecodeStrand` 唤醒补充下一帧。

#### 5.4.2 双驱动适配（UI VSync vs 无头压测）
- **Qt6 多画面 UI**：窗口级唯一 `VsyncScheduler` 挂接 `QQuickWindow::frameSwapped`，在每次 60Hz VSync 中仅遍历 `visible == true` 的窗格调用 `session->pollDueFrame(steadyNowSec)`；仅对返回 `FrameReady` 的 `VideoItem` 标记脏位并参与本帧 RHI 合成。
- **无头单测 / 64 路压测工具**：测试侧运行 1 个单线程时钟循环（例如 60Hz tick），遍历全部会话调用 `pollDueFrame(nowSec)`，既可精确统计每路呈现 FPS、最大帧间隔与 A/V 同步 p95，又无需启动任何 Qt 窗口。

---

### 5.5 按需音频起解与 RT-Safe 混音衔接（阶段 B 落地，阶段 A 预留状态接口）

#### 5.5.1 按需音频状态机
在 32–64 路视频墙下，默认采用 `AudioMixMode::FocusOnly`（仅焦点路出声），支持一键切换 `MixAll`（上限默认 16 轨混音）、单路 `Solo` 与 `Mute`：

```mermaid
stateDiagram-v2
    [*] --> Dormant
    Dormant --> WarmingUp : 设为焦点 / 开启 MixAll / 取消静音
    WarmingUp --> Active : 首块对齐 PCM 入环并实际出声
    Active --> Draining : 失去焦点 / 静音 / 切出混音
    WarmingUp --> Draining : 尚未对齐即切走焦点
    Draining --> Dormant : AudioRouter 双端安全退役完成，释放解码器与 SPSC 槽位
```

#### 5.5.2 切焦点平滑衔接协议（防卡顿、防爆音、防时钟硬跳）
1. **`Dormant`（休眠零开销）**：非出声路不持有 `AudioRouter` 槽位，不开启重采样器；包到来时 `onPacket` 直接丢弃音频包（0 CPU/内存开销），本路视频由 `ExternalClock` 按单调墙钟驱动播放。
2. **`WarmingUp`（快速追齐）**：当用户单击某窗格使其成为焦点时：
   - 异步申请 `AudioRouter` 槽位并激活音频解码；
   - 音频解码在 `DecodeStrand` 中自动丢弃所有 `audioPtsSec < currentVideoClockSec - kAudioCatchupToleranceSec(0.020)` 的过旧音频包，快速追齐当前画面进度；
   - 首块对齐 PCM 推送入 SPSC 无锁环，标记 `fadeIn = true`。
3. **`Active`（10ms 淡入 + 主时钟平滑收敛）**：
   - SDL 实时回调线程检测到首块出声，执行 **10ms 线性淡入**（480 采样点）彻底消除咔哒爆音，同时回写带 `epoch` 的双缓冲 `AudioClockSnapshot`；
   - 本路 `SessionClockSet` 收到首个有效音频时钟快照后，不硬跳画面，而是以平滑收敛斜率（或差值 `< 25ms` 直接对齐、`>= 25ms` 在 200ms 内平滑收敛）将主时钟由 `ExternalClock` 过渡到 `AudioClock`。
4. **RT-Safe 回调零禁忌**：沿用 `xmediaplayer` 经验证的实时安全原则——SDL 回调线程内**绝不加锁、绝不堆分配、绝不打日志、绝不抛异常**；使用栈上浮点累加、`sqrt(N)` headroom 与透明峰值限幅器，槽位回收采用 `Free → Active → Retiring → Free` 双端安全退役。

---

### 5.6 双指标滞回阶梯降载与全局资源治理（`ResourceGovernor`）

#### 5.6.1 4 级解码档位状态机与滞回防抖

```mermaid
stateDiagram-v2
    [*] --> Full
    Full --> DropNonRef : "过载指标超进入阈值持续 >= 500ms"
    DropNonRef --> KeyFrameOnly : "仍超进入阈值持续 >= 500ms"
    KeyFrameOnly --> DropNonRef : "回落至恢复阈值且稳态冷却 >= 2.5s"
    DropNonRef --> Full : "回落至恢复阈值且稳态冷却 >= 2.5s"

    Full --> Suspended : "窗格隐藏 / 最小化"
    DropNonRef --> Suspended : "窗格隐藏 / 最小化"
    KeyFrameOnly --> Suspended : "窗格隐藏 / 最小化"
    Suspended --> Full : "恢复可见 (跳至下一 IDR 关键帧)"
```

- **解码档位语义**：
  - `Full`：`AVDISCARD_DEFAULT`，全帧率解码（焦点/放大路受保护，仅在极端全局硬水位内存告警时才允许干预）；
  - `DropNonRef`：`AVDISCARD_NONREF`，跳过 B 帧/非参考帧，算力立省 30%–50%，视觉仍较流畅；
  - `KeyFrameOnly`：`AVDISCARD_NONKEY`，仅解 IDR 关键帧（通常 1–2 fps 巡检态），CPU 占用压至极低；
  - `Suspended`：隐藏窗格彻底停解，立即清空帧环并归还所有 GPU 表面租约；恢复可见时丢弃至下一个 IDR 关键帧起解，杜绝花屏。
- **滞回触发与恢复阈值表（可配置 `constexpr` 默认基线）**：

| 监测维度 | 触发降档阈值（进入） | 触发回升阈值（恢复） | 防抖时间窗 |
| :--- | :--- | :--- | :--- |
| **SW 解码池排队延迟（p95）** | `> 25 ms` | `< 10 ms` | 降档 `500 ms` / 升档冷却 `2500 ms` |
| **单路视频时钟滞后** | `> 150 ms` | `< 40 ms` | 降档 `500 ms` / 升档冷却 `2500 ms` |
| **全局进程内存水位** | 软水位 `> 1.8 GiB`（触发非焦点逐级降载）/ 硬水位 `> 2.5 GiB`（拒绝新建路 + 收缩包队列） | `< 1.4 GiB` | 降档 `500 ms` / 升档冷却 `3000 ms` |

- **上层显式锁定**：`PlaybackSession::setDecodeTierPolicy(DecodeTierPolicy::Auto | LockFull | LockNonRef | LockKeyFrameOnly)` 允许 UI 或监控业务对特定通道锁定策略（例如 64 路纯巡检大屏直接锁定小格 `LockKeyFrameOnly`）。

#### 5.6.2 D3D11VA 硬解预算与表面池治理
- **全局硬解会话预算**：默认 `kDefaultMaxHwDecodeSessions = 8`（可按 GPU 能力配置 8–12 路）。
- **显式表面池上限**：沿用经验证公式 `poolSize = min(64, dpbRefFrames + reorderFrames + maxInFlightDisplay + margin)`；64 路模式下 `maxInFlightDisplay` 压缩为 `2`，显著降低单路显存占用。
- **防抖分配策略**：
  - 普通**单击切换焦点**时，**绝不强拆并重建硬解上下文**（避免等待下一 IDR 造成 0.5–2s 黑屏定格）；
  - 当用户**双击放大单屏或切至 1×1 / 2×2 布局**时，被隐藏的其余窗格切入 `Suspended` 并立即释放其硬解配额与表面租约；此时原为软解的放大路会在 `DecodeStrand` 捕获下一个 IDR 关键帧边界时，无感平滑升级为 D3D11VA 硬解零拷贝。
- **暂停态防表面池钉死**：窗格暂停时，Qt6 `VideoItem` 将当前 GPU 帧拷贝到自有独立快照纹理并立刻释放引擎 `GpuVideoFrame` 租约，确保暂停路不长期占死解码表面池。

#### 5.6.3 3D 非阻塞有界队列背压
- 升级 `libs/base` 或 `libs/engine` 队列支持 3D 约束：`maxItems`、`maxBytes`、`maxDurationUs`，支持运行时按总活跃路数动态调整水位（如 1 路 → 64 路自动收紧）。
- **满队策略按源类型分离**：
  - **本地/点播源**：满队触发 `setDemandActive(false)` 暂停 `FileDemuxPool` 拉流，绝不丢包；
  - **直播源**：满队按 GOP 边界丢弃非关键旧包直至下一个 IDR 关键帧（`DropToNextKeyFrame`），优先保实时低延迟。

---

## 6. 纯净多路引擎 API 与薄单路 `Player` 封装

### 6.1 核心公共契约草案（`libs/engine/include/mymedia/engine/`）

```cpp
#ifndef MYMEDIA_ENGINE_ENGINE_RUNTIME_H
#define MYMEDIA_ENGINE_ENGINE_RUNTIME_H

#include <mymedia/base/status.h>
#include <mymedia/engine/engine_exports.h>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace mymedia::engine
{
struct EngineRuntimeConfig
{
    std::size_t fileDemuxWorkers{2};
    std::size_t hwDecodeWorkers{2};
    std::size_t swDecodeWorkers{0}; // 0 表示自动取 max(2, cores - 2)
    uint32_t maxHwDecodeSessions{8};
    uint64_t softMemoryBudgetBytes{1800ULL * 1024ULL * 1024ULL};
    uint64_t hardMemoryBudgetBytes{2500ULL * 1024ULL * 1024ULL};
};

struct EngineRuntimeStats
{
    std::size_t activeSessions{0};
    std::size_t visibleSessions{0};
    uint32_t activeHwSessions{0};
    double swQueueWaitP95Ms{0.0};
    uint64_t totalQueuedPacketBytes{0};
    uint64_t processWorkingSetBytes{0};
    uint64_t degradedSessionCount{0};
};

class PlaybackSession;

class MYMEDIA_ENGINE_API EngineRuntime
{
public:
    explicit EngineRuntime(const EngineRuntimeConfig& config = {});
    ~EngineRuntime();

    EngineRuntime(const EngineRuntime&) = delete;
    EngineRuntime& operator=(const EngineRuntime&) = delete;

    std::shared_ptr<PlaybackSession> createSession();
    EngineRuntimeStats stats() const;
    void shutdown() noexcept;

private:
    struct Impl;
    std::shared_ptr<Impl> m_impl;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_ENGINE_RUNTIME_H
```

- **`PlaybackSession`** 提供完整单路控制与观测面：
  - 生命周期：`open(url)` / `openWithSource(std::shared_ptr<IMediaSource>)` / `start()` / `pause()` / `resume()` / `seek(targetSec, mode)` / `close()`
  - 调度与治理：`setVisible(bool)`、`setPriority(DecodePriority)`、`setDecodeTierPolicy(DecodeTierPolicy)`、`setAudioAudible(bool)`、`switchStreamProfile(StreamProfile)`
  - 统一呈现：`pollDueFrame(double steadyNowSec)`
  - 观测快照：`stats()`（含当前解码档位、HW/SW 状态、队列 3D 水位、丢帧数、当前 `StreamEpoch`、主时钟）

### 6.2 薄单路 `Player` 重新封装
完成纯净的 `EngineRuntime` + `PlaybackSession` 后，面向简单单路调用的 `Player` 仅作为轻量组合封装（不持有任何独立线程、解码器或屏障）：
- 内部持有一个 `std::shared_ptr<EngineRuntime>`（支持外部注入共享运行时，或默认使用单路轻配置实例）和 1 个 `std::shared_ptr<PlaybackSession>`；
- 若调用方仍习惯推送式 `IVideoSink`，仅在薄封装层由 1 个极简节拍器调用 `pollDueFrame()` 转发给 `IVideoSink`，而 Qt6 应用直接对接 `EngineRuntime` + `PlaybackSession::pollDueFrame()`，零冗余线程。

---

## 7. 三阶段演进落地路线与验收门禁

### 阶段 A：纯净多路核心调度地基（`libs/base` + `libs/engine`）
- **核心交付**：
  1. 3D 非阻塞有界队列（支持条数/字节/时长 + `minAcceptedEpoch` 截断 + 动态分档水位）；
  2. `MediaPacket`、`IMediaSource`（双模抽象 + 主/子码流钩子）、本地 `FFmpegFileSource` 与 2–4 线程 `FileDemuxPool`；
  3. `EngineRuntime`、`DecodeScheduler`（HW/SW 双域池 + 3 级优先级 + Aging + `DecodeStrand` 单帧量子）与 `ResourceGovernor`（滞回阶梯降载 + 线程分级）；
  4. 纯净 `PlaybackSession`（无阻塞 Epoch 围栏、`pollDueFrame` 裁决、软解全链路 + 音频按需框架）及薄单路 `Player` 重新封装；
  5. 彻底移除旧 `PlayerPipeline` 与阻塞式 `ControlBarrier`。
- **测试规划**（遵循 `AGENTS.md` 镜像目录）：
  - `tests/libs/base/case_bounded_packet_queue.cpp`（3D 水位、Epoch 截断、直播 DropToIDR）
  - `tests/libs/engine/case_decode_scheduler.cpp`（双域隔离、Strand 严格串行、单帧量子、优先级与防饥饿）
  - `tests/libs/engine/case_epoch_fence.cpp`（64 路并发随机 Seek 零死锁、Latest-wins、旧帧零串出）
  - `tests/libs/engine/case_resource_governor.cpp`（滞回防抖不震荡、隐藏停解与恢复跳 IDR）
  - `tests/integration/case_multistream_headless.cpp`（1 / 4 / 16 / 32 / 64 路本地无头并发压测）
- **阶段 A 门禁**：
  - 64 路无头并发运行稳定 30s，**总活跃 OS 线程 ≤ 28**，零死锁、零崩溃、零内存泄漏；
  - 焦点路稳态呈现 FPS ≥ 29.5（1080p30 素材），高频并发 Seek 下工作池无饥饿与死锁；
  - DLL / Static 双预设全量 CTest 100% 通过，公共头零 FFmpeg 泄露。

### 阶段 B：D3D11VA 硬解零拷贝 + RT-Safe 按需音频 + 64 路完整压测
- **核心交付**：
  1. D3D11VA 硬解设备上下文、全局硬解预算（默认 8–12 路）、显式表面池上限、隐藏释放 + 放大 IDR 顺势升硬解、暂停独立纹理快照；
  2. 全局 RT-Safe `AudioRouter`（SPSC 无锁环 + 10ms 淡入 + `sqrt(N)` headroom + 双端安全退役）+ 切焦点快速追齐与主时钟平滑收敛；
  3. 升级 `apps/player_qt6` 对接 `EngineRuntime` + 唯一 `VsyncScheduler` 拉取 `pollDueFrame()`，落地 1/4/9/16/32/64 分屏网格、双击放大与实时 OSD 调度观测面板。
- **阶段 B 门禁**：
  - 16 路与 64 路（含硬解配额与软解滞回降载）长稳运行无 OOM、总工作集满足预算红线；
  - 焦点切屏音频零爆音、音频回调 p99 < 500 μs、稳态欠载 = 0、焦点路 A/V 同步 abs p95 ≤ 40 ms；
  - 隐藏窗格 GPU 租约立即归零（`outstandingLeases == 0`），双击放大在下一 IDR 平滑升级硬解。

### 阶段 C：纯自研极简 `libs/protocol` + 直播 1→N 扇出
- **核心交付**：
  1. 独立 `libs/protocol`（仅依赖 Boost.Asio，参考 ZLMediaKit / SRS / `xmediaplayer` 状态机自研 RTMP / HTTP-FLV / RTSP / MPEG-TS 无栈解析器），通过 `IMediaSource` 的 `PushAsync` 模式零阻塞接入引擎；
  2. `SourceManager` Single-Flight 单飞去重 + 单 Strand `LiveStreamHub` 1→N 扇出 + 慢订阅者隔离；
  3. 直播断线指数退避重连与无转码直录（`StreamRecorder`）。
- **阶段 C 门禁**：
  - 64 路混合直播流全链路 **0 阻塞 I/O 线程**，同源 16/64 窗格仅建立 **1 条上游连接**（服务端带宽节省 ≥ 93%）；
  - 模拟单路断网/慢盘录制时，其余正常窗格 FPS 与延迟零抖动；
  - `libs/engine` 与 `libs/protocol` 编译期彻底解耦，头文件隔离测试通过。

---

## 8. 风险清单与对策

| 风险项 | 触发场景 | 架构对策 |
| :--- | :--- | :--- |
| **共享池内意外阻塞导致死锁** | 在 `DecodeStrand` 或 `FileDemuxPool` 中误调用阻塞锁/条件变量/同步网络 I/O | 代码规范强约束所有共享池任务非阻塞；单元测试引入 64 路高并发随机 Seek + 限缩 2 线程池极限压测门禁 |
| **D3D11 设备上下文锁竞争** | 8–12 路硬解并发提交与 Qt6 RHI 渲染争抢同一 `ID3D11DeviceContext` | 限制 HW 提交池为 2–4 线程并精简临界区仅包裹提交调用；隐藏/暂停路立即归还表面租约 |
| **滞回降载反复震荡** | 负载临界点附近频繁在 `Full` 与 `DropNonRef` 间切换 | 强制分离进入阈值与恢复阈值，降档观察窗 500ms、升档冷却窗 2.5–3s，并允许上层锁定档位 |
| **切焦点音频时钟跳变或爆音** | 静音窗格切到焦点时音画 PTS 相差数百毫秒 | `WarmingUp` 阶段丢弃早于 `videoClk - 20ms` 的旧音频包，首块强制 10ms 淡入，主时钟渐进收敛而非瞬时硬跳 |
| **MinGW64 下跨 DLL 释放与导出问题** | `MYMEDIA_BUILD_SHARED=ON` 时 `MediaPacket` / `VideoFrame` 跨 DLL 析构 | 所有跨边界载体均携带自定义 deleter 的 `std::shared_ptr`；沿用 DLL + Static 双构建与导出检查门禁 |
