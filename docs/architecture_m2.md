# MyMedia M2 架构设计文档（完整单路点播）

> **状态横幅**：本文档已由 [architecture_concurrency_refactor.md](architecture_concurrency_refactor.md) 取代并归档，仅保留作历史背景参考。

> 状态：已完成并验收（含 Player 三模块拆分与审查 P1 全清）  
> 前置基线：[architecture_m1.md](architecture_m1.md)、[AGENTS.md](../AGENTS.md)  
> 适用范围：`libs/base`、`libs/engine`、`apps/player_sdl` 及对应 `tests/` 单元与集成测试

---

## 1. M2 目标与架构红线

### 1.1 演进目标
将 M1（只能从头播到尾的最小可播原型）升级为**状态严密、响应快、无花屏、无串音、无死锁、支持实时交互控制的完整单路点播引擎**，核心能力包括：
- 完整播放生命周期状态机（`Idle` / `Opened` / `Playing` / `Paused` / `EndOfFile` / `Stopped` / `Error`）
- 暂停与无跳变恢复（Pause / Resume），暂停期间零 CPU 忙等、恢复瞬间零延迟续播
- 异步非阻塞、支持高频拖拽合并（Latest-wins）的精准 Seek 与关键帧 Seek
- 基于 **两阶段同步屏障（`ControlBarrier`）+ 单调代次（`StreamEpoch`）** 的全链路冲洗机制
- 行业标准 `EndOfFile` 停末帧保活语义（支持播完后随时 Seek 回拖或直接重播）
- 面向未来 Qt6 前端与多模块编排的引擎单实例异步事件观察者（`IPlayerObserver`）

### 1.2 必须延续的 M1 架构红线（不可回退）
1. **三层单向无环架构**：`apps/player_sdl` → `libs/engine` → `libs/base`，保持 DLL / Static 双预设构建通过。
2. **FFmpeg 零泄露边界**：`libs/base`、`libs/engine/include/mymedia/engine/`、`apps/player_sdl` 与 `mymedia_tests_public` 零 FFmpeg 依赖、零 `libs/engine/src/` 包含路径。
3. **编码与测试约定**：严格遵守 [AGENTS.md](../AGENTS.md)（零裸 `new`/`delete`、头文件 `#ifndef` 守卫、成员变量 `m_` 前缀而公开纯 DTO 无前缀、`{}` 初始化、显式类型声明、无魔法数字、`.clang-format` 校验、测试镜像目录结构）。
4. **职责分工不变**：`VideoDecoder` 不内置 `sws_scale`；`AudioDecoder` 在解码线程输出统一 `48kHz / 2ch / S16` PCM；SDL 音频回调零 FFmpeg 调用、零堆分配。

---

## 2. 核心架构决策与主流方案权衡记录（ADR）

本节沉淀 M2 讨论阶段对标主流播放器（**ffplay / mpv / VLC / ExoPlayer / Chromium** 及参考实现 **xmediaplayer**）后拍板的 8 项核心决策：

| 编号 | 决策主题 | 拍板方案 | 备选方案与取舍原因 |
| :--- | :--- | :--- | :--- |
| **ADR-1** | Seek 并发冲洗与防乱序 | **VLC / xmediaplayer 式两阶段同步屏障（`ControlBarrier`）+ 单调 `StreamEpoch`**，覆盖全下游三线程（`VideoDecode` / `AudioDecode` / `VideoPresent`） | 对比 ffplay 无屏障 `FlushPacket` 哨兵：虽然哨兵代码更简，但两阶段屏障保证 Phase 2 执行 `av_seek_frame` 与时钟重置时所有下游停在确定安全点且队列全空，天然消除呈现线程睡眠竞态、优雅支持暂停态首帧预览，且**同一套屏障机制可直接复用于 M6 直播断线重连与流参数切换（ConfigTransition）**。 |
| **ADR-2** | Seek 定位精度 | **默认精准 Seek（`SeekMode::Accurate`）**，API 同步预留 `SeekMode::KeyFrame` | `AVSEEK_FLAG_BACKWARD` 定位前关键帧后，由音视频解码线程在同代次内静默丢弃 `pts < targetSec` 的帧；大 GOP 下仍能精准落点，同时为未来“拖拽过程中实时预览走 KeyFrame、松手走 Accurate”预留枚举。 |
| **ADR-3** | Seek 调用与暂停/EOF 语义 | **`seek()` 异步非阻塞 + Latest-wins 合并**；`Paused` / `EndOfFile` 态下 Seek 默认保持暂停并渲染目标首帧预览，音频同步静默预热；`EndOfFile` 态调 `resume()` 自动从头重播 | 异步非阻塞避免高频连按或 UI 拖拽卡顿主线程；Latest-wins 直接覆盖未执行的旧目标并中断在途 Preroll；音频在硬件暂停态下预填首批目标 PCM，使 `resume()` 时实现零延迟音画对齐。 |
| **ADR-4** | EOF 生命周期 | **行业标准 `EndOfFile` 保活语义**（对齐 ExoPlayer `STATE_ENDED` / mpv `keep-open` / VLC） | 播完后画面定格末帧、时钟停在结尾、工作线程通过条件变量挂起而非退出；用户随时可 Seek 或重播，仅显式 `stop()` 才回收线程。脚本化自动退出由应用层（`--auto-exit` / `--max-duration-ms`）观察到 `EndOfFile` 后自行 `stop()`。 |
| **ADR-5** | `IAudioOutput` 契约演进 | 新增 `setPaused(bool)`、`flush(StreamEpoch)`，升级 `setEof(StreamEpoch)` 与 `ClockUpdateCallback(double, StreamEpoch)` | 面向 M3 独立 `libs/backends/audio_sdl` 提前固化清晰语义：`setPaused(true)` 直接冻结声卡保留 PCM 实现零延迟恢复；`flush(newEpoch)` 清空缓冲、打断阻塞且不置永久 `abort`；`setEof(epoch)` 消除 `flush` 与 `setEof` 并发时的 TOCTOU 卡死；回调带 `epoch` 彻底杜绝陈旧音频回调污染新时钟。 |
| **ADR-6** | 事件通知与总线分层 | **引擎每实例独立出口 `IPlayerObserver::onEvent(const PlayerEvent&) noexcept`**（锁外直调 + 禁重入契约）；不在 `engine`/`base` 引入全局事件总线 | 规避 M5 16 路并发下的全局总线串扰与生命周期残留，并规避 Windows 多 DLL 下模板 `EventBus` 的 `type_info`/静态单例分裂陷阱。事件总线属于上层 UI 多模块解耦设施，未来 M4/M5 只需在应用层用薄适配器将各 `Player` 的 `PlayerEvent` 附带 `paneId` 转发给总线或 Qt 信号槽。 |
| **ADR-7** | 队列背压演进 | **M2 保持 `BoundedQueue<T>` 按条数（`maxItems`）限流**，新增 `beginFlush()` / `endFlush()` | 聚焦状态机与屏障稳定性；将条数 + 字节 + 时长（3D 水位）留到 M6 网络流缓冲时统一演进。 |
| **ADR-8** | 倍速播放（Playback Speed） | **本轮标记 TODO，暂不实现音频变速** | 待后续评估具体音频保调方案（如 FFmpeg `libavfilter` 级联 `atempo` vs 轻量纯 C `Sonic`）后再单独设计接入，避免过早引入未使用代码；时钟与文档保留扩展注释点。 |

---

## 3. 播放状态机与线程行为模型

### 3.1 状态迁移图

```mermaid
stateDiagram-v2
    [*] --> Idle
    Idle --> Opened : open() 成功
    Idle --> Error : open() 失败

    Opened --> Playing : start()
    Opened --> Stopped : stop()

    Playing --> Paused : pause()
    Playing --> EndOfFile : 音视频全部排空到达 EOF
    Playing --> Playing : seek() 保持播放
    Playing --> Stopped : stop()
    Playing --> Error : 解封装/解码/输出严重错误

    Paused --> Playing : resume()
    Paused --> Paused : seek() 保持暂停并预览目标首帧
    Paused --> Stopped : stop()
    Paused --> Error : Seek/解码严重错误

    EndOfFile --> Paused : seek() 回拖并预览目标首帧
    EndOfFile --> Playing : resume() 自动从 startSec 重播
    EndOfFile --> Stopped : stop()
    EndOfFile --> Error : Seek/解码严重错误

    Stopped --> Opened : 再次 open() 成功
    Error --> Opened : 再次 open() 成功
    Error --> Stopped : stop()
```

### 3.2 API 状态合法性与行为契约表

| 方法 | 允许调用状态 | 目标状态 | 关键行为说明 |
| :--- | :--- | :--- | :--- |
| `open(url, videoSink, audioOutput, observer)` | 任意状态 | `Opened` / `Error` | 若已有运行实例先自动 `stop()`；打开流与解码器/音频输出，初始化 `m_epoch = kInitialEpoch`。 |
| `start()` | `Opened` | `Playing` | 锚定初始外部时钟，启动音频设备与工作线程。非 `Opened` 状态返回 `InvalidArgument`。 |
| `pause()` | `Playing` / `Paused` | `Paused` | 幂等：`Playing → Paused` 时冻结时钟、`audioOutput->setPaused(true)`、挂起 `VideoPresent` 并通知 `StateChanged`；其他状态返回错误。 |
| `resume()` | `Paused` / `Playing` / `EndOfFile` | `Playing` | `Paused → Playing` 恢复时钟与声卡、唤醒 `VideoPresent`；`EndOfFile → Playing` 等价于异步投递 `{targetSec = startSec, mode = Accurate, autoPlay = true}` 重播；`Playing` 幂等成功。 |
| `seek(targetSec, mode)` | `Playing` / `Paused` / `EndOfFile` | `Playing` 保持 `Playing`；`Paused` / `EndOfFile` 落入 `Paused` | 异步非阻塞、Latest-wins 覆盖待处理请求；`targetSec` 自动 clamp 到 `[startSec, startSec + durationSec]`；`Idle` / `Opened` / `Stopped` / `Error` 返回错误。 |
| `stop()` | 任意状态 | `Stopped` | 幂等：取消并打断所有阻塞（队列 / 音频输出 / 屏障 / 控制 CV），反序 join 全部线程，关闭设备与解码器。 |
| `isFinished()` | 任意状态 | 只读查询 | 当状态为 `EndOfFile`、`Stopped` 或 `Error` 时返回 `true`（保持与 M1 调用习惯兼容）。 |

### 3.3 各状态下的 4 线程挂起策略（零 CPU 忙等）

| 线程 | `Playing` | `Paused`（无待预览帧） | `EndOfFile` | `Stopped` |
| :--- | :--- | :--- | :--- | :--- |
| **`Demux`** | 读包推入音视频包队列 | 包队列满后自然阻塞在 `BoundedQueue::push()`，遇 Seek/Stop 立即唤醒 | 不退出，在 `m_controlCv` 上休眠等待新 Seek 或 Stop | 立即退出循环并 join |
| **`VideoDecode`** | 解码推入视频帧队列 | 帧队列满后自然阻塞在 `BoundedQueue::push()`，遇 Barrier/Stop 立即唤醒 | 排空解码器后不退出，挂起等待 Barrier 进入新代次或 Stop | 立即退出循环并 join |
| **`AudioDecode`** | 解码重采样推入 `IAudioOutput` | 预填满 `IAudioOutput` 槽位后阻塞在 `pushFrame()`（声卡已暂停零发声），遇 `flush`/Stop 唤醒 | 调用 `audioOutput->setEof(localEpoch)` 排空后不退出，挂起等待 Barrier 或 Stop | 立即退出循环并 join |
| **`VideoPresent`** | 查 `SyncClockSet` 精准等待/丢帧/上屏 | 阻塞在暂停条件变量 `m_controlCv` 上零消耗（若处于 Seek 预览态则先消费 1 帧上屏再挂起） | 上屏完最后一帧后标记视频到达 EOF，挂起等待 Barrier 或 Stop | 立即退出循环并 join |

---

## 4. 公开接口与领域模型演进（零 FFmpeg / 零 SDL）

所有对外契约均位于 `libs/engine/include/mymedia/engine/`，严格维持纯 C++17 与跨 DLL ABI 友好。

### 4.1 `media_types.h` 新增类型
```cpp
using StreamEpoch = uint64_t;
inline constexpr StreamEpoch kInvalidEpoch{0};
inline constexpr StreamEpoch kInitialEpoch{1};

enum class PlayerState
{
    Idle,
    Opened,
    Playing,
    Paused,
    EndOfFile,
    Stopped,
    Error
};

enum class SeekMode
{
    Accurate,
    KeyFrame
};

enum class PlayerEventType
{
    StateChanged,
    Error,
    SeekCompleted
};

struct PlayerEvent
{
    PlayerEventType type{PlayerEventType::StateChanged};
    PlayerState state{PlayerState::Idle};
    StreamEpoch epoch{kInvalidEpoch};
    double positionSec{kInvalidPts};
    base::Status error{};
};
```

### 4.2 `video_frame.h` 与 `audio_frame.h`
- `VideoFrame` 新增纯 DTO 字段：`StreamEpoch epoch{kInitialEpoch};`
- `AudioFrame` 新增纯 DTO 字段：`StreamEpoch epoch{kInitialEpoch};`

### 4.3 `interfaces.h` 演进
```cpp
class IVideoSink
{
public:
    virtual ~IVideoSink() = default;
    virtual void onVideoFrame(VideoFrame frame) = 0;
};

class IAudioOutput
{
public:
    using ClockUpdateCallback = std::function<void(double audioPtsSec, StreamEpoch epoch)>;
    virtual ~IAudioOutput() = default;
    virtual base::Status open(const AudioSpec& spec, ClockUpdateCallback onClockUpdate) = 0;
    virtual void start() = 0;
    virtual void stop() = 0;
    virtual void close() = 0;
    virtual void setPaused(bool paused) = 0;
    // 清空内部缓冲 PCM、更新输出代次、复位 EOF 状态，并立即打断阻塞中的 pushFrame() / setEof()
    // 不会置永久 abort，后续新代次帧可继续推送
    virtual void flush(StreamEpoch newEpoch) = 0;
    virtual bool pushFrame(AudioFrame frame) = 0;
    // 仅当 epoch 与当前输出代次一致时才执行排空等待；若已被 flush(newEpoch) 或 abort() 立即返回
    virtual void setEof(StreamEpoch epoch) = 0;
    virtual void abort() = 0;
};

class IPlayerObserver
{
public:
    virtual ~IPlayerObserver() = default;
    // 契约：
    // 1. 可能由引擎内部工作线程或调用线程在释放内部锁后同步触发；
    // 2. 实现必须轻量、非阻塞且不抛异常；
    // 3. 严禁在回调内部同步调用 Player::stop() 或 Player::open()（否则会导致自 join 死锁）；
    //    UI 层应仅记录状态或投递异步消息到主线程事件循环（如 SDL_PushEvent / Qt QueuedConnection）。
    virtual void onEvent(const PlayerEvent& event) noexcept = 0;
};
```

### 4.4 `player.h` 演进

M2 最终实现采用 `player.cpp` facade、`player_control.h/.cpp` 控制状态与同步、`player_pipeline.h/.cpp` 解码管线的三模块结构。`Player::mediaInfo()` 按值返回媒体信息快照，避免暴露内部对象生命周期。
```cpp
struct PlayerStats
{
    uint64_t decodedVideoFrames{0};
    uint64_t presentedVideoFrames{0};
    uint64_t droppedVideoFrames{0};
    uint64_t decodedAudioFrames{0};
    double masterClockSec{kInvalidPts};
    StreamEpoch epoch{kInvalidEpoch};
};

class MYMEDIA_ENGINE_API Player
{
public:
    Player();
    ~Player();
    // videoSink / audioOutput / observer 均为借用指针，调用方需保证在 stop() 返回前保持存活。
    // open / start / pause / resume / seek / stop 需由宿主控制线程串行调用（状态查询方法线程安全）。
    base::Status open(const std::string& url, IVideoSink* videoSink, IAudioOutput* audioOutput,
        IPlayerObserver* observer = nullptr);
    base::Status start();
    base::Status pause();
    base::Status resume();
    base::Status seek(double targetSec, SeekMode mode = SeekMode::Accurate);
    void stop();

    PlayerState state() const;
    bool isFinished() const;
    MediaInfo mediaInfo() const;
    PlayerStats stats() const;
    base::Status status() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
```

---

## 5. 核心内部机制详述

### 5.1 `BoundedQueue<T>` 可恢复冲洗机制（`libs/base`）

M1 的 `BoundedQueue<T>` 只有粘性 `abort()` 和仅唤醒写端的 `clear()`，无法在线程不退出的前提下安全打断读/写阻塞并复用队列。M2 新增一对对称接口：

- `void beginFlush()`：
  1. 持 `m_mutex` 锁；
  2. 置 `m_flushing = true`，清空 `m_items`，复位 `m_eof = false`；
  3. 调用 `wakeAll()`，唤醒所有阻塞在 `push()` 或 `pop()` 上的线程，使其立即返回 `false`。
- `void endFlush()`：
  1. 持 `m_mutex` 锁；
  2. 置 `m_flushing = false`；
  3. 调用 `wakeAll()`，队列恢复正常读写。
- `push()` / `pop()` 谓词同步增加 `m_flushing` 检查：处于 `m_flushing` 期间的新旧调用一律立即返回 `false`，保证在屏障 Phase 1 → Phase 2 窗口期内绝无残留数据混入队列。

### 5.2 两阶段同步屏障 `ControlBarrier`（`libs/engine/src/control_barrier.h/.cpp`）

`ControlBarrier` 独立封装在 `mymedia_engine_internal` 内部，供 `Player` 编排并接受独立白盒单测，未来 M6 可直接复用于直播断线重连和流配置切换。

#### 参与者模型
- 发起方（Leader）：`Demux` 线程（唯一执行 `av_seek_frame`、重置时钟和队列切换的线程）。
- 参与方（Participants）：所有处于运行态的下游线程，数量由实际打开的流决定：
  - 音视频双轨：`3`（`VideoDecode`、`AudioDecode`、`VideoPresent`）
  - 纯视频：`2`（`VideoDecode`、`VideoPresent`）
  - 纯音频：`1`（`AudioDecode`）

#### 核心接口草案
```cpp
class ControlBarrier
{
public:
    void reset(std::size_t participantCount, StreamEpoch initialEpoch = kInitialEpoch);

    // Demux 侧 Phase 1：发布新屏障代次，阻塞直到全部参与者完成本地清理并 ACK，或被 abort() 打断。
    // 返回 false 表示已被 abort() 中止。
    bool beginPhase1(StreamEpoch targetEpoch);

    // Demux 侧 Phase 2：在安全点独占操作（av_seek_frame / 时钟重置 / 队列 endFlush）完成后放行所有参与者。
    void releasePhase2(StreamEpoch targetEpoch);

    // 参与者侧：检查是否有比本地代次更新的屏障请求。
    StreamEpoch requestedEpoch() const;

    // 参与者侧：完成本地 flush 后调用，上报 ACK 并阻塞等待 Demux 放行 Phase 2（或被 abort() 打断）。
    // 返回 false 表示已被 abort() 中止。
    bool ackAndWait(StreamEpoch targetEpoch);

    // 停机/出错时调用：立即唤醒所有停在 Phase 1 或 Phase 2 上的线程。
    void abort();
};
```

#### 全链路 Seek 时序图（含 Latest-wins 与暂停态预览）

```mermaid
sequenceDiagram
    autonumber
    participant Caller as 宿主控制线程
    participant Ctrl as ControlState (Mutex/CV)
    participant DMX as Demux 线程
    participant BAR as ControlBarrier
    participant VDEC as VideoDecode
    participant ADEC as AudioDecode
    participant VPRE as VideoPresent
    participant AUD as IAudioOutput / MediaClock

    Caller->>Ctrl: seek(targetSec, mode) 覆盖 pendingSeek (Latest-wins)<br/>递增 m_requestedEpoch, 唤醒 m_controlCv
    Note over Caller: 立即返回 Ok（非阻塞）

    DMX->>Ctrl: 检测到 pendingSeek，取出最新目标与 newEpoch
    Note over DMX: === Phase 1：打断阻塞 & 集合全下游 ===
    DMX->>AUD: videoPackets/audioPackets/videoFrames.beginFlush()<br/>audioOutput.flush(newEpoch)
    DMX->>Ctrl: 唤醒 pause/EOF 挂起线程
    DMX->>BAR: beginPhase1(newEpoch)

    par 下游三线程并发响应冲洗
        VDEC->>VDEC: pop/push 返回 false -> 检查 barrier.requestedEpoch()<br/>执行 VideoDecoder::flush()
        VDEC->>BAR: ackAndWait(newEpoch)
    and
        ADEC->>ADEC: pop/pushFrame/setEof 返回 -> 检查 barrier.requestedEpoch()<br/>执行 AudioDecoder::flush() (重置 Swr)
        ADEC->>BAR: ackAndWait(newEpoch)
    and
        VPRE->>VPRE: pop/pauseWait 返回 -> 丢弃在途旧帧<br/>重置 nextPts
        VPRE->>BAR: ackAndWait(newEpoch)
    end

    BAR-->>DMX: 全部参与者 ACK 到达（Phase 1 完成）
    Note over DMX: === Phase 2：安全点独占切换 ===
    DMX->>DMX: Demuxer::seek(targetSec, AVSEEK_FLAG_BACKWARD)
    DMX->>AUD: MediaClock.resetForEpoch(newEpoch, targetSec, targetPaused)<br/>audioOutput.setPaused(targetPaused)<br/>Queues.endFlush()
    DMX->>Ctrl: 写入本代次 SeekPlan (targetSec, mode, previewPending=targetPaused)<br/>若状态由 EndOfFile 切换则更新 state 并锁外通知 StateChanged
    DMX->>BAR: releasePhase2(newEpoch)

    Note over VDEC,VPRE: 全部线程切入 newEpoch 恢复运行
    VDEC->>VDEC: Accurate Preroll（丢弃 pts < targetSec，保底保留末帧）
    ADEC->>ADEC: Accurate Preroll（丢弃 pts < targetSec，预填首批 PCM）
    VPRE->>VPRE: 收到新代次首帧：若暂停态则锚定冻结时钟并上屏 1 帧预览<br/>锁外通知 Observer::onEvent(SeekCompleted)
```

#### 高频连续 Seek（Latest-wins）协作细节
- 每次 `Player::seek()` 仅覆盖单一槽位 `m_pendingSeek` 并自增 `m_pendingSeekSeq`：
  - 若 `Demux` 尚未取走上一请求，旧请求直接被覆盖，**绝不排队积压**；
  - 若 `Demux` 已完成 Phase 2 正在进行 Preroll，新 `seek()` 会立刻再次唤醒 `Demux`（并对包队列做轻量打断或在下一次循环顶部立刻发现 `m_pendingSeekSeq` 变化），马上发起下一轮更现代次的 `ControlBarrier`，**直接中断仍在进行的旧 Preroll**，保证最终落点与用户最后一次拖拽位置完全一致。

### 5.3 `MediaClock` 演进（`libs/engine/src/media_clock.h/.cpp`）

```cpp
class MediaClock
{
public:
    void resetForEpoch(StreamEpoch epoch, double initialPtsSec = kInvalidPts, bool paused = false);
    // 仅当 epoch == m_epoch 且未暂停时接受更新；旧代次回调直接丢弃
    void setPts(double ptsSec, StreamEpoch epoch);
    // 暂停：将当前推算时刻冻结到 m_pausedPts；恢复：以 m_pausedPts 与 Clock::now() 重新锚定，零跳变
    void setPaused(bool paused);
    double getTimeSec() const;
    StreamEpoch epoch() const;
    bool isPaused() const;
    bool isValid() const;
    void reset();

private:
    using Clock = std::chrono::steady_clock;
    mutable std::mutex m_mutex{};
    StreamEpoch m_epoch{kInitialEpoch};
    double m_pts{kInvalidPts};
    double m_pausedPts{kInvalidPts};
    Clock::time_point m_anchor{};
    bool m_paused{false};
    // TODO(M2+): 倍速播放接入时在此增加 m_speed，推算公式升级为 m_pts + (now - m_anchor) * m_speed，
    //            并在 setSpeed() 切换瞬间先按旧倍速结算锚点防止画面跳变。
};
```

- **`SyncClockSet` 行为**：
  - `resetForEpoch(newEpoch, targetSec, paused)` 同时重置 `m_audioClock`（初值 `kInvalidPts`，等待新代次首个有效音频回调激活）与 `m_externalClock`（初值 `targetSec`，作为音频未起播或纯视频/暂停预览时的锚点）；
  - `setPaused(paused)` 同时冻结/恢复 `m_audioClock` 与 `m_externalClock`；
  - `masterTimeSec()` 优先返回有效的 `m_audioClock.getTimeSec()`，否则回退 `m_externalClock.getTimeSec()`。

### 5.4 `Demuxer` 与解码器冲洗演进
- **`Demuxer::seek(double targetSec)`**：
  - 将 `targetSec` 换算为 `AV_TIME_BASE` 微秒整数 `targetUs`；
  - 调用 `av_seek_frame(m_context.get(), kDefaultStreamIndex, targetUs, AVSEEK_FLAG_BACKWARD)`（失败时可尝试针对视频主轨 time_base 回退一次 `av_seek_frame`）；
  - 返回 `base::Status`（由 `ffError()` 统一转换 FFmpeg 错误码）。
- **`Codec::flush()`**：调用 `avcodec_flush_buffers(m_context.get())` 清空解码器内部参考帧与重排缓存。
- **`VideoDecoder::flush()`**：调用 `m_codec.flush()`。
- **`AudioDecoder::flush()`**：
  1. 调用 `m_codec.flush()`；
  2. `m_swr.reset()` 销毁旧重采样上下文（下次收到新代次 `AVFrame` 时由 `setup()` 自动重建），彻底清空重采样滤波器内部延迟采样，避免 Seek 后混入旧声音尾巴；
  3. 重置 `m_nextPts = kInvalidPts`、`m_draining = false`。
- **`DemuxPacket`**：新增 `StreamEpoch epoch{kInitialEpoch};` 字段（在 `Demux` 线程读包后贴上当前 `localEpoch`）。

### 5.5 精准 Seek Preroll 与暂停态预览流程

```mermaid
flowchart TD
    START["Phase 2 放行，切入新代次 localEpoch"] --> CHECK_MODE{"SeekMode == Accurate?"}
    CHECK_MODE -->|"否 (KeyFrame)"| EMIT_DIRECT["直接正常输出解码帧"]
    CHECK_MODE -->|"是 (Accurate)"| SPLIT["并行进入音视频 Preroll"]

    subgraph V_PATH["VideoDecode 线程"]
        V_DEC["解码出 VideoFrame (pts, dur)"] --> V_CMP{"pts + dur < targetSec ?"}
        V_CMP -->|"是 (尚未到达目标)"| V_DROP["暂存至 lastDropped 并丢弃"]
        V_DROP --> V_EOF{"流是否到达 EOF?"}
        V_EOF -->|"否"| V_DEC
        V_EOF -->|"是 (拖到文件极末尾)"| V_FALLBACK["保底推入 lastDropped\n确保不黑屏"]
        V_CMP -->|"否 (已到达目标)"| V_DONE["结束视频 Preroll\n推入目标首帧至 m_videoFrames"]
    end

    subgraph A_PATH["AudioDecode 线程"]
        A_DEC["解码并重采样出 AudioFrame"] --> A_CMP{"frameEndPts < targetSec ?"}
        A_CMP -->|"是"| A_DROP["静默丢弃"]
        A_DROP --> A_DEC
        A_CMP -->|"否"| A_PUSH["结束音频 Preroll\n推入 IAudioOutput\n(Paused 态下声卡暂停，仅静默预填缓冲)"]
    end

    V_DONE --> V_PRE
    V_FALLBACK --> V_PRE
    EMIT_DIRECT --> V_PRE

    subgraph P_PATH["VideoPresent 线程"]
        V_PRE["取出新代次首帧"] --> P_PAUSED{"当前处于 Paused 态\n且 previewPending == true?"}
        P_PAUSED -->|"是"| P_SHOW["锚定冻结时钟至首帧 PTS\n立即上屏 IVideoSink\n发出 SeekCompleted 事件\n挂起等待 resume 或新 Seek"]
        P_PAUSED -->|"否 (Playing)"| P_PLAY["按正常音画同步节拍上屏\n首帧上屏后发出 SeekCompleted 事件"]
    end
```

> **纯音频文件 Seek 完成事件**：当文件无视频流（`!info.hasVideo()`）时，由 `AudioDecode` 在目标点首帧成功写入 `IAudioOutput` 后发出 `SeekCompleted` 事件，保证纯音/纯视/音视频三种媒体流的行为一致。

### 5.6 `SdlAudioOutput` 演进细节
- 新增成员：`engine::StreamEpoch m_epoch{engine::kInitialEpoch};`、`bool m_paused{false};`。
- `setPaused(bool paused)`：加锁更新 `m_paused` 后调用 `SDL_PauseAudioDevice(m_device, paused ? kSdlAudioPaused : kSdlAudioUnpaused)`，**保留 `m_slots` 内已有 PCM**，恢复时立即可播。
- `flush(StreamEpoch newEpoch)`：持 `m_mutex` 将 `m_head = m_count = m_offset = 0`、`m_pendingPeriods = 0`、`m_eof = false`、`m_epoch = newEpoch`，调用 `m_changed.notify_all()`。
- `pushFrame(AudioFrame frame)`：
  - 等待谓词：`m_aborted || m_eof || frame.epoch != m_epoch || m_count < m_slots.size()`；
  - 醒来后若 `m_aborted || m_eof || frame.epoch != m_epoch` 立即返回 `false`（不报错，允许 `AudioDecode` 顺滑进入屏障）。
- `setEof(StreamEpoch epoch)`：
  - 持锁检查：若 `m_aborted || epoch != m_epoch` 立即返回；
  - 否则置 `m_eof = true`，等待 `m_aborted || epoch != m_epoch || (!m_count && !m_pendingPeriods)`。
- `fill()` 音频回调：
  - 持 `try_to_lock` 拷贝 PCM 时记录 `const StreamEpoch callbackEpoch{m_epoch}`；
  - 锁外调用 `m_onClockUpdate(estimatedPts, callbackEpoch)`；即便回调恰好在 `flush(newEpoch)` 瞬间正在执行，其上报的仍是 `oldEpoch`，会被 `MediaClock::setPts` 直接忽略。

---

## 6. 并发安全、死锁防线与边界条件检查清单

### 6.1 四条不可违背的并发不变量
1. **绝不阻塞在屏障之外**：`Demux` 进入 `ControlBarrier::beginPhase1(newEpoch)` 前，必须按序完成：
   - 三个队列（`m_videoPackets`、`m_audioPackets`、`m_videoFrames`）调用 `beginFlush()`；
   - `m_audioOutput->flush(newEpoch)`（若有音频）；
   - 广播 `m_controlCv.notify_all()` 唤醒所有停在暂停或 EOF 状态的线程。
   由此确保所有活跃参与者都能立即跳出阻塞调用、进入屏障并 ACK。
2. **停机与错误最高优先级**：`cancel()` 必须同时打断所有等待点（`m_stopRequested = true` → 队列 `abort()` → `m_audioOutput->abort()` → `m_barrier.abort()` → `m_controlCv.notify_all()`），确保在任意状态（包括 Seek 屏障中途、暂停中、EOF 挂起中）调用 `stop()` 都能毫秒级无死锁回收线程。
3. **禁止持锁回调外部**：`notifyEvent()` 必须在释放所有内部互斥锁之后执行，并用 `try { observer->onEvent(event); } catch (...) {}` 兜底，既避免回调读取 `player.state()`/`player.stats()` 时发生锁重入死锁，又防止异常跨越 DLL 边界导致进程中止。
4. **纯单向锁序**：内部锁严格遵守单向获取序，绝不交叉嵌套持有：`m_controlMutex` 不在持有时调用 `IAudioOutput` / `IVideoSink` / `IPlayerObserver` 或等待 `ControlBarrier`。

### 6.2 关键边界用例清单
- **纯视频 / 纯音频文件**：`ControlBarrier` 参与者数动态匹配（2 或 1）；EOF 判定仅等待实际存在的轨道（`m_videoEof && m_audioEof`）；纯视频全程以 `m_externalClock` 为主时钟，暂停/Seek 均正常冻结与锚定。
- **拖拽越界与文件极末尾**：`seek(-10.0)` clamp 到 `startSec`；`seek(duration + 100.0)` clamp 到 `startSec + durationSec`，视频精准 Preroll 保底输出最后一帧，绝不黑屏或卡死。
- **高频连按 Seek（压力场景）**：连续触发 20+ 次 `seek()`，仅需保证 Latest-wins 收敛到最后一次目标、零崩溃、零花屏、零死锁，最终 `stats().epoch` 单调递增且画面时间落于最后目标附近。
- **暂停态中 `stop()` / EOF 态中 `stop()`**：立即唤醒全部挂起线程并干净退出，不泄漏资源。
- **连续 `pause()` / `resume()`**：幂等处理，连续暂停恢复后时钟不漂移、无快进追帧现象。

---

## 7. `apps/player_sdl` 极简验证壳定位

`apps/player_sdl` 在 M2 阶段仅定位为**引擎功能验证程序**（未来 M4 将由 Qt6 QML 客户端取代，不承载复杂 UI 交互），保持代码精简：
- **命令行参数**：
  - `mymedia_player_sdl <media_file> [--max-duration-ms <ms>] [--log-file <path>] [--auto-exit]`
  - 默认遇到 `EndOfFile` 时停留在最后一帧等待用户交互；传入 `--auto-exit` 或 `--max-duration-ms` 到达上限时自动 `stop()` 退出（便于自动化回归脚本）。
- **基础验证按键**：
  - `Space`：暂停 / 恢复（若当前处于 `EndOfFile`，则从头重播）
  - `Left` / `Right`：向后 / 向前 `5s` 精准 Seek
  - `R`：从头重播（`seek(startSec)` + `resume()`）
  - `Esc` / 关闭窗口：退出
- **状态可视化**：最小化更新窗口标题显示当前状态与播放进度（如 `MyMedia [Playing] 00:12 / 01:30`），并挂载简易 `IPlayerObserver` 记录状态迁移日志。

---

## 8. 暂缓项（TODO）与后续里程碑衔接

- **TODO（倍速播放 / 保调变速）**：
  - M2 本轮暂不实现倍速调节；待后续确定最终音频保调方案（如 FFmpeg `libavfilter` 级联 `atempo` vs 轻量单文件 `Sonic`）后再增量引入。
  - `MediaClock` 与本文档已预留变速扩展注释；接入时重点处理 `MediaClock` 变速无跳变锚定及输出 PCM 媒体时长换算（`outSamples / sampleRate * speed`）。
- **与 M3 衔接**：M2 固化后的 `IAudioOutput`（含 `setPaused` / `flush(epoch)` / `setEof(epoch)`）将平滑演进为 M3 的 `libs/backends/audio_sdl`。
- **与 M4 / M5 衔接**：`IPlayerObserver::onEvent(PlayerEvent)` 在 M4 中可直接桥接至 Qt6 `QueuedConnection` 信号槽，在 M5 16 路并发中由上层按 `paneId` 汇入应用层事件总线，引擎始终保持每实例完全隔离。
- **与 M6 衔接**：`ControlBarrier` 两阶段同步屏障与 `StreamEpoch` 将直接复用于直播断线重连和流参数动态变更（`ConfigTransition`）。

---

## 9. 结对编程分步实施与确认路线

为了便于一步步评审、编码与验证，建议按以下 **6 个独立可验证步骤** 顺序推进（每完成一步均通过双预设构建 + 对应单测 + `clang-format` 校验后再进入下一步）：

| 步骤 | 目标模块 | 核心改动 | 本步验收标准 |
| :---: | :--- | :--- | :--- |
| **Step 1** | `libs/base` 队列冲洗 | `BoundedQueue` 新增 `beginFlush()` / `endFlush()` | `case_bounded_queue.cpp` 新增冲洗打断阻塞与冲洗后复用用例，双预设通过 |
| **Step 2** | `libs/engine` 两阶段屏障 | 新增 `control_barrier.h/.cpp`（`mymedia_engine_internal`） | 新增白盒单测 `case_control_barrier.cpp`（多参与者 ACK、并发放行、abort 防死锁、连续代次），双预设通过 |
| **Step 3** | `libs/engine` 时钟与解封装/解码冲洗 | `MediaClock`（暂停无跳变 + Epoch 过滤）；`Demuxer::seek()`；`Codec`/`VideoDecoder`/`AudioDecoder::flush()` | 扩展 `case_media_clock.cpp` 与 `case_demux_decode.cpp`（Seek + Flush 后解码无残留），双预设通过 |
| **Step 4** | 公开契约与 `SdlAudioOutput` 适配 | 更新 `media_types.h`、`video_frame.h`、`audio_frame.h`、`interfaces.h`、`player.h`；更新 `SdlAudioOutput` | 扩展 `case_sdl_audio_output.cpp`（`setPaused`、`flush(epoch)`、`setEof(epoch)` 过期即返），保持公共头零 FFmpeg 编译隔离通过 |
| **Step 5** | `Player` 核心状态机与管线编排 | 实现 M2 `player.cpp`（完整状态机、两阶段屏障编排、精准/关键帧 Seek Preroll、暂停态预览与音频预热、EOF 保活、`IPlayerObserver`） | 新增/扩展集成回归 `case_player_control.cpp`（Pause/Resume、Accurate/KeyFrame Seek、暂停态 Seek 预览、高频 Seek 压测、EOF 保活与重播、Observer 状态序列），双预设全量通过 |
| **Step 6** | `apps/player_sdl` 验证壳与实机联调 | `main.cpp` 接入极简验证按键、`--auto-exit`、状态标题与观察者日志 | 1080p 真实样片实测（连续暂停恢复、快速来回 Seek、播完 EOF 后回拖与重播），DLL + Static 双预设全量 CTest & `clang-format` 归档验收 |
