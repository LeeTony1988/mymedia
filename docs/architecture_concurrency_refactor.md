# MyMedia 并发、渲染与控制面重构架构设计（ADR 与分阶段改造计划）

> **状态**：已拍板定稿（待按阶段实施）  
> **日期**：2026-12-29  
> **适用范围**：`libs/engine`、`libs/protocol`、`apps/player_qt6`、`tests/` 及构建预设  
> **配套背景**：`.scratch/architecture-review/` 架构评审与代码审计结论  
> **核心纪律**：**彻底清理老旧实现，不兼容旧双轨代码，保持方案与代码简洁。**

---

## 1. 目标定位与问题定义

### 1.1 产品与工程目标

1. **产品定位**：面向 **日常 1–8 路高质量播放** 的桌面多画面播放器；同时最大路数 **`N` 支持灵活配置**（如 16 / 32 / 64），用于压力测试与极限验证。**不再为假想的“64 路监控墙”牺牲 1–8 路日常播放的画质、流畅度与代码简洁性。**
2. **渲染与播放质量**：1–8 路（含 4K / 60 fps / 10-bit P010）实现 **同设备 D3D11VA 真 0 拷贝**，无花屏、无绿边、无莫名其妙的全局连坐降帧。
3. **乐观 UI（Optimistic UI）交互**：所有用户操作（打开/切源、关闭/全关、播放/暂停、拖进度条 Seek、切布局、音量/焦点切换）GUI 线程 **0 阻塞即时响应**，通过全链路代次栅栏防止异步乱序与滑块回弹。
4. **统一可控的并发底座**：全引擎物理 OS 线程由唯一 `ThreadManager` 托管，禁用裸 `std::thread`；默认开启 `libs/protocol` 异步直播栈；用只读 `ResourceMonitor` 替代脆弱的全局自动降档控制环。

### 1.2 现存 6 大核心问题

| 编号 | 现存问题 | 根因 |
| :--- | :--- | :--- |
| P1 | **线程分散失控** | `std::thread` 散落在 `FileDemuxPool`、`DecodeScheduler`、`RuntimeDispatcher`、`StreamRecorder`、`Player`、UI `m_openPool` 等处，缺统一命名、配额、卡死回收与分阶段退出。 |
| P2 | **Demux 固定小池队头阻塞** | 固定 2 线程 `FileDemuxPool` 混入阻塞型网络流/慢盘/重 Seek；2 路慢源可堵死全仓；`enqueueSeek` 无配额插队头会饿死正常播放。 |
| P3 | **Decode 调度失衡与 `DeviceLock` 串行** | HW 60 ms 老化阈值与静态配额会饿死非焦点高帧率路；`DecodeStrand::close()` 同步等待阻塞调用者；宽泛全局 `DeviceLock` 包含 12 ms 等槽与 CPU 回读，8 路 4K 必然锁饱和。 |
| P4 | **GPU 假零拷贝** | 解码与渲染分属两颗 D3D11 设备，每帧 2 次全帧 GPU 拷贝 + 跨设备 KeyedMutex + 渲染线程 5 s 超时雷 + 每帧 `Flush()`。 |
| P5 | **全局自动降档连坐与监控盲区** | `ResourceGovernor` 用全局 P95/音频欠载连坐全部普通路降档（2.5 s 恢复窗口）；隐藏路仍占 `activeSessions` 预算；缺少 VRAM 显存监控。 |
| P6 | **GUI 同步阻塞与无效轮询** | `close`/`setVisible`/`m_openPool.waitForDone` 在 GUI 线程同步等待；`VsyncScheduler` 8 ms 兜底定时器每帧误触发且最小化空转；暂停 Seek 预览帧不上屏。 |

---

## 2. 架构决策记录（ADR）

| ADR 编号 | 决策内容 | 淘汰方案 | 关键约束 / 影响 |
| :--- | :--- | :--- | :--- |
| **ADR-CR-01** | **定位收敛为“日常 1–8 路高质量 + 可配 `N` 压测”** | 继续按 64 路监控墙硬预算设计全系统 | 默认缓冲、调度与渲染优先保障 1–8 路全帧率画质；`N` 放开配置用于压测验证扩展性。 |
| **ADR-CR-02** | **引入 `EngineRuntime` 持有的唯一 `ThreadManager`** | 各模块散落 `std::thread` + 外挂独立回收器 | 全仓禁止裸 `std::thread`；统一管理物理线程创建、命名、优先级、热复用、卡死 `Reclaiming`、分阶段有序 `shutdown` 与遥测。 |
| **ADR-CR-03** | **Demux 改为 Chromium 风格弹性阻塞组（`DemuxElasticGroup`）** | 固定 2 线程 `FileDemuxPool`；或每路永久独占线程 | 挂在 `ThreadManager` 下，支持 `MayBlock` 阻塞超阈值动态补偿扩线程 + 空闲缩容 + 卡死异步 `Reclaiming`；每源 Strand 串行；Seek 独立队列配额防插队；UI `m_openPool` 一并收口；**彻底删除 `FileDemuxPool`**。 |
| **ADR-CR-04** | **`MYMEDIA_BUILD_PROTOCOL=ON` 默认开启，直播主路直走异步 Reactor + `LiveStreamHub`** | 默认 `OFF` 让 FFmpeg 直播进本地池 | RTMP/RTSP/HTTP-FLV 默认走 `libs/protocol`（`IoContextPool` 纳入 `ThreadManager`）+ `LiveStreamHub`；补齐 Digest、Aggregate、终止语义与 HTTPS/HLS 回落 FFmpeg（走 `DemuxElasticGroup`）。 |
| **ADR-CR-05** | **保留 `DecodeScheduler` 三域隔离，worker 收归 `ThreadManager` 并升级调度** | 改为每路独立视频/音频解码线程 | 保持 `DecodeHw` / `DecodeSw`（惰性启动）/ `DecodeAudio`（高优）三域物理隔离；升级为“低帧水位/欠载优先 + 焦点优先 + HW 老化阈值降至 16–20 ms”；`DecodeStrand::closeAsync()` 全异步化。 |
| **ADR-CR-06** | **GPU 渲染改为 Chromium 风格“同设备真 0 拷贝”，不保留跨设备双拷贝兜底** | 保留 `D3D11SharedFrameRing` 双轨；或跨设备单拷贝 | 宿主 D3D11 设备开启 `VIDEO_SUPPORT + MultithreadProtected` 注入引擎；`BIND_DECODER \| BIND_SHADER_RESOURCE` + `TextureArray` + `uvScale` 裁剪 + 延迟 1 个 `frameSwapped` 归还 `AVFrame` lease；硬件不支持直接由 `getHardwareFormat` 回落软解；**彻底删除 `D3D11SharedFrameRing` / `SharedFrameConsumer` / KeyedMutex / Flush**。 |
| **ADR-CR-07** | **彻底移除 `ResourceGovernor`，新增 Chromium 风格只读 `ResourceMonitor`** | 保留全局自动降档并微调阈值 | 删除全局滞回降档状态机与 100 ms 全局采样锁；新增只读 `ResourceMonitor`（热路径原子计数 + 按需低频 CPU/RAM/VRAM 采样 + `MemoryPressure` 准入）；缓冲按 `visibleActiveSessions` 查表；仅单路持续严重 lag 时本路自救。 |
| **ADR-CR-08** | **GUI 控制面全面贯彻“乐观 UI + 代次栅栏”** | 保留同步 `close()`/`setVisible()` 仅做小修 | 所有引擎控制接口对 GUI 线程 O(1) 非阻塞；全链路 `sessionGeneration` + `StreamEpoch` 防乱序与回弹；修 `VsyncScheduler` 兜底（≥33 ms）与最小化停视频保音频；打通暂停 Seek 预览。 |
| **ADR-CR-09** | **彻底清理原则：不保留老旧兼容层与双轨代码** | 新旧路径共存加开关切换 | 同步删除废弃类、废弃配置字段、废弃旧测试断言并同步刷新 `docs/roadmap.md`，确保代码库单一事实来源。 |

---

## 3. 总体架构与清理边界

### 3.1 重构后并发与渲染全景图

```mermaid
flowchart TD
    subgraph UI["Qt6 乐观 UI 控制面与合成层（GUI 线程 0 阻塞）"]
        MPC["MultiPaneController（乐观更新 + sessionGeneration 栅栏）"]
        VS["VsyncScheduler（frameSwapped 驱动 + >=33ms 兜底 + 最小化挂起）"]
        VI["VideoItemRenderer（同设备 QRhi TextureArray 真 0 拷贝 + 延迟 1 帧释放 Lease）"]
    end

    subgraph Engine["EngineRuntime 逻辑执行层（无裸 std::thread）"]
        PS["PlaybackSession（Epoch Fence + 非阻塞 O(1) 控制面 + 局部单路自救）"]
        SM["SourceManager + LiveStreamHub（1->N 扇出 + GOP 缓存）"]
        DEG["DemuxElasticGroup（MayBlock 弹性阻塞组 + 每源 Strand + Seek 配额）"]
        PROTO["libs/protocol（默认 ON · Asio 异步 Reactor）"]
        DS["DecodeScheduler（三域：DecodeHw / DecodeSw惰性 / DecodeAudio高优）"]
        AR["AudioRouter（RT-Safe 无锁混音 + 按需起解）"]
        RM["ResourceMonitor（只读原子计数 + CPU/RAM/VRAM 采样 + 压力准入）"]
    end

    subgraph Base["统一物理线程与设备底座"]
        TM["ThreadManager（唯一 OS 线程工厂 · 命名/优先级/热复用/Reclaiming/分阶段关闭）"]
        HOST["HostD3D11Device（VIDEO_SUPPORT + MultithreadProtected 注入共享）"]
    end

    MPC -- "O(1) 异步控制 (openAsync/closeAsync/seek/setVisible)" --> PS
    VS -- "到期帧拉取 (pollDueFrame)" --> PS
    PS -- "NativeD3D11Texture + AVFrame Lease" --> VI
    VI -. "下一次 frameSwapped 后归还 Lease" .-> PS

    PS --> SM
    SM -- "RTMP/RTSP/HTTP-FLV" --> PROTO
    SM -- "本地文件 / HLS / HTTPS" --> DEG
    PS --> DS
    DS -- "音频 PCM" --> AR
    PS -. "只读原子上报" .-> RM

    DEG --> TM
    PROTO --> TM
    DS --> TM
    PS -- "closeAsync 后台收尾" --> TM
    DS -- "D3D11VA 解码 (同设备)" --> HOST
    VI -- "QRhi 直接采样 (同设备)" --> HOST
```

### 3.2 彻底清理清单（不双轨、不留遗留）

重构完成后，以下老旧模块/机制必须彻底移除：

1. **删除 `FileDemuxPool`**（`libs/engine/src/file_demux_pool.h/.cpp`）→ 由 `DemuxElasticGroup` 完整替代。
2. **删除 `ResourceGovernor`**（`libs/engine/src/resource_governor.h/.cpp`、`WaitSamples` 中仅用于全局降档的耦合逻辑、`EngineRuntimeInternal::sampleResources()` 100 ms 锁采样、`PlaybackSession` 内 `govern()` / `m_hysteresis` / `m_fileStartupEnd` / `m_leavingSparseTier`）→ 由 `ResourceMonitor` + 纯函数预算表 + 单路自救完整替代。
3. **删除跨设备双拷贝 GPU 链路**：
   - 删除 `libs/engine/src/d3d11_shared_frame_ring.h/.cpp`；
   - 删除 `apps/player_qt6/shared_frame_consumer.h/.cpp`；
   - 删除 `gpu_interop.h` 中的 `SharedFrameRingHandle`、`SharedTextureSlotLease`、`GpuCopy` / `SharedRingSlot` / `KeyedMutex` 常量与遥测字段；
   - 删除 `HwDeviceContext` 独立创建第二颗 D3D11 设备的逻辑（改为接收宿主设备注入）。
4. **删除分散的裸线程与私有线程池**：
   - 删除 `RuntimeDispatcher` 私有线程实现（改为 `ThreadManager` 的 `Control` 组）；
   - 删除 `MultiPaneController::m_openPool`（`QThreadPool` 打开池合并进引擎 `DemuxElasticGroup`）；
   - 删除 `worker_thread.h` 中的裸 `retireWorker()` 分散回收逻辑；
   - `DecodeScheduler`、`StreamRecorder`、`IoContextPool` 不再各自持有 `std::thread`。
5. **删除过时/误导兼容项**：
   - 删除 `MultiPaneController` 中 `m_replayPending` 无上限静默重试逻辑；
   - 统一音量/gain 模型，删除多套冲突量程（0..1 / 0..2 / 0..4）；
   - 清理 `docs/roadmap.md` 中过时的“M4–M7 待讨论”状态，并在旧文档顶部标注已归档。

---

## 4. 核心子系统详细设计

### 4.1 统一线程管理模块（`ThreadManager`）

- **位置**：`libs/engine/src/thread_manager.h/.cpp`（由 `EngineRuntime` 独占持有实例，**禁止全局单例**，保证多实例单元测试隔离）。
- **头文件保护**：`MYMEDIA_ENGINE_THREAD_MANAGER_H`。
- **角色划分（`ThreadRole`）**：

| `ThreadRole` | 线程模型 | 默认配置 | 优先级 | 说明 |
| :--- | :--- | :--- | :--- | :--- |
| `Demux` | **弹性阻塞组（`ElasticGroup`）** | 常驻 `kMinDemuxWorkers = 2`；上限 `maxStreams + kDemuxReclaimHeadroom`（默认 `8 + 8 = 16`，压测随 `N` 自动放大） | Normal | 托管本地文件与 FFmpeg 网络源的 `open`/`read`/`seek`，允许阻塞补偿与卡死 `Reclaiming` |
| `ProtocolIo` | **固定事件循环组（`FixedGroup`）** | `kProtocolIoWorkers = 2`（可配 2–4） | Normal | 承载 `libs/protocol` 的 Boost.Asio `io_context` |
| `DecodeHw` | **固定计算组（`FixedGroup`）** | `kDefaultHwDecodeWorkers = 2`（可配 2–4，惰性启动） | AboveNormal | D3D11VA 轻量提交 |
| `DecodeSw` | **固定计算组（`FixedGroup`）** | 上限 `min(8, max(2, cores - 2))`（**完全惰性启动**，纯硬解时 0 线程） | Normal | CPU 软解与像素格式转换 |
| `DecodeAudio` | **固定单线程（`FixedGroup(1)`）** | 固定 1 条（惰性启动） | AboveNormal | 按需音频解码与重采样 |
| `Control` | **串行组（`FixedGroup(1)`）** | 固定 1 条（惰性启动） | Normal | 承载 `closeAsync()` 后台收尾与回调防自锁分派 |
| `Recorder` | **独占租约（`DedicatedLease`）** | 按需借用，停录归还热池 | Normal | 磁盘无转码直录写盘 |

- **关键机制**：
  1. **统一线程身份与命名**：所有托管线程入口由 `ThreadManager` 统一设置 `thread_local ThreadRole t_currentRole`（彻底替代 3 套分散的 `isWorkerThread()`），在 Windows 上调用 `SetThreadDescription()` 命名（如 `mm.demux.0`、`mm.dec.hw.0`、`mm.dec.aud`）。
  2. **`ScopedBlockingCall` 弹性阻塞补偿（参考 Chromium）**：
     - `Demux` worker 在进入可能阻塞的 `avformat_open_input` / `av_read_frame` / `av_seek_frame` 前创建 `ScopedBlockingCall`；
     - 若阻塞持续超过 `kBlockingCompensateThresholdMs = 10 ms`（或显式标记 `WillBlock`）且就绪队列仍有等待任务，在未达 `maxBudget` 前自动唤醒热线程或新增 1 条补偿 worker 顶上；
     - 阻塞解除后，多余空闲线程在 `kIdleWorkerKeepAliveSec = 30 s` 后自动退出并回收。
  3. **非阻塞卡死回收（`Reclaiming`）**：
     - 某条 Demux 任务在 `cancel()` 后仍卡在 DNS / SMB / 半开 TCP 内核态时，它被标记为 `Reclaiming`（继续占 1 个预算槽防止死链无限增殖），GUI 与其他源完全不受阻塞；
     - 线程退出前在最后一步置 `finished = true` 并唤醒轻量 reaper，**reaper 仅对 `finished == true` 的线程调用 `join()`**，绝不被单个卡死线程堵住。
  4. **分阶段有序停机**：提供 `shutdownGroup(ThreadRole)` 与最终兜底 `shutdownAll(kShutdownTimeoutMs = 1500 ms)`，严格按顺序停机：
     `Sessions cancel → Demux → ProtocolIo → Decode(Hw/Sw/Audio) → AudioRouter → Control → ThreadManager 有界回收`。
     - 单元测试模式断言 `reclaimingCount() == 0` 捕获真实泄漏；主程序退出若遇极端 OS 内核阻塞超时，安全记录告警而不调用危险的 `TerminateThread`。

---

### 4.2 `DemuxElasticGroup` 与默认直播主路

1. **取代 `FileDemuxPool` 与 UI `m_openPool`**：
   - `FFmpegFileSource` 的 `open`、`pullBatch`、`requestSeek` 全部提交到 per-source 逻辑 Strand，运行在 `ThreadManager` 的 `Demux` 弹性阻塞组上；
   - **单次批让出双上限**：`pullBatch` 满足“最多 `kDemuxBatchPackets = 6` 包 **或** 累计耗时超过 `kDemuxBatchBudgetUs = 2000`”即让出；
   - **Seek 独立队列与配额**：不再无条件插入队头，改为独立 `m_seekQueue` 与正常 `m_readQueue` 按 `2:1` 交替调度，保证狂拖某路进度条时其余路不断流；
   - **网络超时收敛**：FFmpeg 网络 `rw_timeout` / `stimeout` 从 10 s 缩至 `kDefaultNetworkTimeoutUs = 4'000'000`（4 s），并全程挂载 `interrupt_callback`。
2. **`libs/protocol` 默认开启（`MYMEDIA_BUILD_PROTOCOL=ON`）**：
   - 根 `CMakeLists.txt` 及全部 `CMakePresets.json` / `CMakeUserPresets.json` 将 `MYMEDIA_BUILD_PROTOCOL` 默认设为 `ON`；
   - 默认流后端为 `protocol`：RTMP / RTSP / HTTP-FLV 走 `libs/protocol` 异步 Reactor（`IoContextPool` 线程由 `ThreadManager(ProtocolIo)` 托管）+ `SourceManager` 单飞去重 + `LiveStreamHub` 1→N 扇出；
   - 明确回落规则：`file://`、本地路径、`hls`（`.m3u8`）、`https://`、`rtmps://` 自动走 FFmpeg 源并进入 `DemuxElasticGroup`（因有弹性阻塞补偿，绝不堵死本地文件）；
   - 同步补齐协议栈生产缺口（对应原审计 C-06）：RTSP/HTTP Digest 鉴权、RTMP Aggregate(22) 拆包、正常关闭/TEARDOWN/非 chunked FLV EOF 与异常断线的终止语义区分、Linux loopback 测试兼容。

---

### 4.3 `DecodeScheduler` 三域隔离与调度升级

保留现有 `DecodeDomain` 三域物理隔离与 `DecodeStrand` 单帧量子状态机，并做 4 项精炼升级：

1. **线程全交 `ThreadManager`**：移除 `DecodeScheduler` 内部的 `std::thread` 成员，改为从 `ThreadManager` 获取 `DecodeHw`、`DecodeSw`、`DecodeAudio` 三组托管 worker；其中 **`DecodeSw` 惰性启动**，1–8 路全硬解时零软解线程占用。
2. **调度升级（面向 1–8 路全员丝滑 + 压测可控）**：
   - **急需帧水位优先（防饿死）**：在 `DecodeStrand` 附带轻量原子标志 `m_urgent`（当本路帧环 `bufferedFrames == 0` 且处于可见播放态时置 `true`）；调度器优先服务 `m_urgent` 的可见路，再按 `High(焦点) > Normal > Low` 排程——彻底杜绝“焦点囤满 4 帧还插队，旁路帧环见底掉帧”的现象；
   - **缩短 HW 老化阈值**：`kHwAgingThresholdMs` 从 `60.0 ms` 降至 **`16.0 ms`**（匹配 60 fps 帧间隔），保护非焦点高帧率路；
   - **控制命令高优保留**：Flush / Seek 首帧解码继续保留 `m_controlBoost`。
3. **异步关闭**：新增 `DecodeStrand::closeAsync(onClosed)`，GUI 线程只置 `m_closing = true` 立刻返回，不阻塞在 `m_inFlightCondition`；若当前有在途量子，由 `Control` 线程或最后一个量子结束回调完成资源释放。
4. **音频 watcher 精简**：`runAudio()` 仅遍历 `audible == true` 的会话（FocusOnly 模式下仅 1 路），消除 O(N) 无效唤醒与加锁。

---

### 4.4 同设备 D3D11VA 真 0 拷贝渲染链路（Chromium 风格，单轨简洁）

彻底抛弃“双设备 + 4 槽共享环 + KeyedMutex + 私有纹理二次拷贝 + 每帧 `Flush()`”，改为单一、干净的 **同设备真 0 拷贝**：

```mermaid
sequenceDiagram
    participant Host as HostD3D11Device (唯一 D3D11 设备)
    participant Dec as DecodeHw Worker (FFmpeg D3D11VA)
    participant Sess as PlaybackSession (帧环)
    participant Render as VideoItemRenderer (QRhi 渲染线程)
    participant Win as QQuickWindow (frameSwapped)

    Note over Host: VIDEO_SUPPORT | BGRA_SUPPORT<br/>SetMultithreadProtected(TRUE)
    Host->>Dec: 注入同一 ID3D11Device / Context
    Dec->>Dec: avcodec_send/receive (轻锁保护提交)<br/>输出 Texture2DArray (BIND_DECODER | SRV)
    Dec->>Sess: 推送 NativeD3D11Frame (含 AVFrame Lease)
    Render->>Sess: pollDueFrame() 取出帧
    Render->>Render: QRhiTexture::createFrom(TextureArray)<br/>Shader 按 slice + uvScale(visible/coded) 直接采样绘制
    Note over Render: 保留上一帧 Lease，绝不在 Draw 后立刻释放！
    Win->>Render: 下一次 frameSwapped 信号到达
    Render->>Dec: 释放上一帧 AVFrame Lease -> 归还 DPB 切片
```

#### 关键实现契约（4 条防花屏硬约束）

1. **唯一宿主设备注入**：
   - `HostD3D11Device::initialize()` 创建带 `D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT` 的设备，并强制调用 `ID3D11Multithread::SetMultithreadProtected(TRUE)`；
   - `EngineRuntime::configureHostD3D11Device(void* device, void* context, uint64_t luid)` 接收宿主设备，`HwDeviceContext` 直接 `AddRef` 复用（不再自建独立设备）；
   - `HwDeviceContext::DeviceLock` 仅包裹轻量的 FFmpeg `avcodec_send_packet / avcodec_receive_frame` 提交（彻底移除锁内等槽与锁内 CPU 回读，持锁时长压缩至亚毫秒～1 ms 级）。
2. **表面池与绑定标志**：
   - `AVD3D11VAFramesContext::BindFlags = D3D11_BIND_DECODER | D3D11_BIND_SHADER_RESOURCE`；
   - `initial_pool_size` 必须覆盖：`DPB(16) + reorder(4) + displayInFlight(2) + deferredRelease(2) + margin(2) = 26`；
   - 支持 `DXGI_FORMAT_NV12`（8-bit）与 `DXGI_FORMAT_P010`（10-bit）；若某流编码/驱动在 `getHardwareFormat` 阶段探测 SRV 不支持，直接干净回落软解（无中间拷贝双轨）。
3. **Qt6 `QRhiTexture` 数组切片与 UV 裁剪**：
   - `GpuVideoFrame` 精简为纯原生描述符：
     - `nativeTexture`（`ID3D11Texture2D*`，由 `frameLease` 保活）、`arraySlice`、`arraySize`、`codedWidth / codedHeight`、`visibleWidth / visibleHeight`、`nativeFormat`（`Nv12` / `P010`）、`std::shared_ptr<const void> frameLease`（持有 `AVFrame` 引用）；
   - `VideoItemRenderer` 用 `QRhiTexture::TextureArray` 导入 `nativeTexture`（Y 平面 `R8`/`R16`，UV 平面 `RG8`/`RG16`），Shader 改为 `sampler2DArray`，传入 `uniform float uSlice` 与 `uniform vec2 uUvScale = (visibleW / codedW, visibleH / codedH)`，彻底消除 1088 宏块对齐底部绿边；同时透传色域（BT.601/BT.709）与全/限幅范围。
4. **延迟归还 Lease 与暂停快照**：
   - `VideoItemRenderer` 维护 `m_currentLease` 与 `m_retiredLeases`：新帧上屏后把旧帧 Lease 移入 `m_retiredLeases`，**等到下一次 `QQuickWindow::frameSwapped` 回调触发后再清空 `m_retiredLeases`**，保证同设备 Immediate Context 上 3D 渲染命令严格排在解码器覆写同一切片之前，杜绝 DPB 花屏；
   - 暂停时立刻将当前可见画面拷贝到一张私有 2D 纹理快照并释放 `AVFrame` lease，确保暂停窗格不占用硬解表面池；
   - 检测到 `GetDeviceRemovedReason() != S_OK` 时标记硬解失效并优雅降级软解。

---

### 4.5 移除 `ResourceGovernor`，引入只读 `ResourceMonitor`（参考 Chromium）

彻底删除全局自动降档控制环，拆分为 3 个职责单一的轻量部分：

1. **只读 `ResourceMonitor`（`libs/engine/src/resource_monitor.h/.cpp`）**：
   - **热路径零锁**：各模块（`PlaybackSession`、`ThreadManager`、`HwDeviceContext`、`AudioRouter`）仅做 `std::atomic`（`relaxed`）递增/更新，无全局 100 ms 采样锁；
   - **低频系统采样（按需开启，500 ms 周期）**：
     - 进程 CPU 占用；
     - RAM WorkingSet（`GetProcessMemoryInfo`）；
     - **VRAM 显存监控**：Windows 调用 `IDXGIAdapter3::QueryVideoMemoryInfo()`，实时读取 `CurrentUsage`（当前显存占用）与 `Budget`（OS 显存预算）；
   - **内存压力等级（`MemoryPressureLevel`：`None / Moderate / Critical`）**：
     - `None`：正常播放，绝不干预画质；
     - `Moderate`（RAM > 软阈值或 VRAM > 80% Budget）：仅通知空闲/隐藏会话释放多余预读缓存，**不降可见路帧率**；
     - `Critical`（RAM > 硬阈值或 VRAM > 95% Budget）：`createSession()` 拒绝新建防 OOM，并收紧包队列至最小安全档。
2. **简洁静态预算表（按 `visibleActiveSessions` 计算）**：
   - 队列容量、帧环深度、软解 `codecThreadCount` 全部按 **当前可见且在播的路数（`visibleActiveSessions`）** 查表，隐藏路不计入可见档位：
     - `1–4` 路：包队列 `128 包 / 16 MiB / 3.0 s`，帧环 `6` 帧，软解 `4/2` 线程；
     - `5–8` 路：包队列 `96 包 / 8 MiB / 2.0 s`，帧环 `4` 帧，软解 `2` 线程；
     - `9–16` 路（压测）：包队列 `48 包 / 4 MiB / 1.5 s`，帧环 `3` 帧，软解 `1` 线程；
     - `≥17` 路（大 N 压测）：包队列 `24 包 / 1 MiB / 0.8 s`，帧环 `2` 帧，软解 `1` 线程。
   - **硬解席位焦点优先**：默认 `maxHwDecodeSessions = 8`（日常 1–8 路全硬解）；压测 `N > 8` 时，切焦点到软解窗格可抢占非焦点硬解席位（在下一 IDR 切换）。
3. **本路局部自救（零跨路连坐）**：
   - 第一层：呈现端 `pollDueFrame` 按时钟跳过过期帧；
   - 第二层：仅当**本路自身**持续 `clockLagMs > 200 ms` 超过 1.0 s，才仅对**本路自身**临时设 `AVDISCARD_NONREF` 追赶，一旦 `clockLagMs < 40 ms` 立刻恢复 `AVDISCARD_DEFAULT`。

---

### 4.6 乐观 UI（Optimistic UI）控制面与呈现节拍

#### 1. 引擎控制面非阻塞契约
- `PlaybackSession` 所有面向 GUI 线程的方法（`openAsync`、`closeAsync`、`setVisible`、`seek`、`setPaused`、`setPriority`、`setAudible`）必须 **O(1) 非阻塞返回**；
- 禁止在 GUI 线程内获取 `m_videoGate`、等待 `m_inFlightCondition` 或调用 `thread.join()`；
- `setVisible(bool)` 首行短锁判断无变化直接短路，状态变化仅写原子标志并唤醒 Strand 异步挂起/恢复。

#### 2. 全链路代次栅栏（防乱序、防滑块回弹）
- 每个窗格维护 `m_openRequestId`、`m_sessionGeneration`、`StreamEpoch` 三级单调递增代次：
  - **开/切源**：GUI 立刻清旧画面切 `Opening`，递增代次，旧源立刻 `cancel()` + `closeAsync()` 丢后台，迟到回调全部静默丢弃；
  - **关/全关**：GUI 立刻重置 `PaneObject` 为 `Idle`、清空 `VideoItem`、注销 `VsyncScheduler`，将 `shared_ptr<PlaybackSession>` 移交 `Control` 线程异步清理；
  - **播放/暂停**：统一维护目标意图 `m_desiredPaused`（Latest-Wins），修复 `Opening` 期间 `Pause All → Play All` 状态反转（原 C-09）；
  - **拖动 Seek**：GUI 滑块与时间显示立即停在目标位置不回弹，丢弃旧 `StreamEpoch` 的位置上报与视频帧；暂停态置 `m_waitForLanding = true`，允许 `VsyncScheduler` 拉取新 epoch 首帧刷新画面与暂停快照（修复原 C-07）；
  - **失败回滚**：移除无上限 `m_replayPending` 静默重试（原 C-08），最新代次失败时显式回滚并提示错误；
  - **音量/Gain 统一**：统一量程语义（如 `volume 0.0–1.0` 与显式增益开关分离），消除 ControlBar 与 Console 互相跳变（原 C-13）。

#### 3. `VsyncScheduler` 与最小化优化
- `kFallbackTickIntervalMs` 从 `8 ms` 改为 **`33 ms`**（`≥ 2 × 16.6 ms`），正常 `frameSwapped` 节拍下 `tick / swap ≈ 1.0`；
- 监听 `QQuickWindow::visibilityChanged` / `isExposed()`：窗口最小化或未曝光时暂停视频轮询并将各路视频置不可见停解，音频保持正常播放，进度查询在最小化期间直接读取 `AudioRouter` 实时时钟。

#### 4. `PlaybackSession` 瘦身建议
- 借移除 `ResourceGovernor` 和共享环之机，将目前 2700+ 行的 `playback_session.cpp` 按职责拆分为内部协作单元（不暴露公共头）：
  - `session_state.h`（状态与 Epoch 控制）
  - `session_demux_bridge.cpp`（收包、背压、Seek 桥接）
  - `session_video_pipeline.cpp`（视频解码量子、零拷贝帧环、本路自救）
  - `session_audio_pipeline.cpp`（按需音频起解、压缩历史追齐）

---

## 5. 分阶段改造计划与验收门禁

每阶段结束必须满足**可编译、全量单测绿灯、无双轨遗留**后才进入下一阶段。

### Phase 0：工程卫生与基线收口（0.5–1 天）
- **改动**：
  - 将当前未跟踪的必需源码整理归档/提交基线，修正 `.gitignore`（忽略 `compile_commands.json`、`.cache/`）；
  - 拆分 CTest 标签：`fast`（单元测试，≤2 min，无外部媒体依赖）与 `e2e/real`（真窗 jank 与 3 min 真实素材），修补 `tests/cases_config.txt` 漏项；
  - 更新 `docs/roadmap.md` 与旧架构文档状态标注。
- **门禁**：干净 checkout 构建通过，`ctest -L fast` 全绿。

### Phase 1：`ThreadManager` + `DemuxElasticGroup`（替换 `FileDemuxPool` 与 `m_openPool`）（3–4 天）
- **新增**：
  - `libs/engine/src/thread_manager.h/.cpp`（含 `ScopedBlockingCall`、`Reclaiming`、`ThreadRole`、分阶段 `shutdownGroup`）
  - `libs/engine/src/demux_elastic_group.h/.cpp`
  - 对应单测：`tests/libs/engine/case_thread_manager.cpp`、`tests/libs/engine/case_demux_elastic_group.cpp`
- **删除/替换**：
  - 删除 `file_demux_pool.h/.cpp`、`worker_thread.h`、`RuntimeDispatcher` 私有线程、`MultiPaneController::m_openPool`；
  - `FFmpegFileSource` 网络超时缩至 4 s，接入 `DemuxElasticGroup` + Seek `2:1` 配额；
  - `StreamRecorder`、`Control` 线程全部接入 `ThreadManager`。
- **门禁**：
  - 故障注入测试：2 路可控阻塞 3 s 的慢源 + 4 路本地文件同时播放/Seek，断言本地文件首包与 Seek `< 200 ms` 完成、不被拖死；
  - 100 次连续快速 `open → cancel → close` 卡死源测试，断言 GUI 0 阻塞且 `shutdown` 后 `reclaimingCount == 0`。

### Phase 2：`DecodeScheduler` 接入 `ThreadManager` 与调度升级（2–3 天）
- **改动**：
  - `DecodeScheduler` 全部 worker 迁入 `ThreadManager`（`DecodeSw` 惰性启动、`DecodeAudio` 高优）；
  - 实现 `m_urgent` 低帧水位优先 + HW 老化阈值 `16 ms` + `DecodeStrand::closeAsync()`；
  - `runAudio()` 仅监控 `audible` 会话。
- **门禁**：
  - 单测验证：1–8 路纯硬解时 `DecodeSw` 活跃线程数为 `0`；焦点满帧环时非焦点空帧环优先拿到量子；`closeAsync()` 不阻塞调用线程。

### Phase 3：移除 `ResourceGovernor`，落地只读 `ResourceMonitor`（2–3 天）
- **新增**：
  - `libs/engine/src/resource_monitor.h/.cpp`（含 DXGI `QueryVideoMemoryInfo` VRAM 采样与 `MemoryPressureLevel`）
  - `tests/libs/engine/case_resource_monitor.cpp`
- **删除/替换**：
  - 删除 `resource_governor.h/.cpp`、`EngineRuntimeInternal::sampleResources()`、`PlaybackSession` 全局降档状态机；
  - 缓冲/帧环/软解线程数改按 `visibleActiveSessions` 查表；
  - 实现 15 行级单路自救（仅本路 `clockLag > 200 ms` 持续 1 s 局部 `AVDISCARD_NONREF`）。
- **门禁**：
  - 注入 1 路重负载/音频欠载，断言其余 7 路 `decodeTier` 始终为 `Full`（零连坐）；
  - 32 路切回 4 路可见后，断言 4 路包队列上限恢复到 4 路档位；VRAM/RAM 指标可正常读取。

### Phase 4：同设备 D3D11VA 真 0 拷贝（彻底删除跨设备共享环）（4–5 天）
- **改动**：
  - `HostD3D11Device` 开启 `VIDEO_SUPPORT | BGRA_SUPPORT` + `SetMultithreadProtected(TRUE)` 并注入 `EngineRuntime`；
  - `HwDeviceContext` 复用宿主设备，移除独立设备创建，收缩 `DeviceLock` 仅包 `send/receive`；
  - `VideoDecoder` 配置 `BIND_DECODER | BIND_SHADER_RESOURCE` 与 `initial_pool_size = 26`，输出精简 `NativeD3D11Texture` + `AVFrame` Lease（不支持则回落软解）；
  - `VideoItemRenderer` 改用 `QRhiTexture::TextureArray` + `sampler2DArray` + `uSlice` + `uUvScale` + 延迟至下一次 `frameSwapped` 归还 Lease + 暂停快照；
  - **彻底删除** `d3d11_shared_frame_ring.*`、`shared_frame_consumer.*` 及相关 KeyedMutex/SharedHandle 代码。
- **门禁**：
  - 真机验证 1/4/8 路 1080p60、4/8 路 4K30、4 路 HEVC Main10（P010）：
    - 0 GPU 拷贝、0 CPU 回读、0 花屏/0 底部绿边（截图/像素精度对比）；
    - 关闭/切源后 `outstandingLeases == 0`；
    - 连续 3 min Loop（`Hevc10BitLoop180s`）全绿，p99 稳定、0 降档、0 欠载。

### Phase 5：乐观 UI 控制面与呈现节拍重构（3–4 天）
- **改动**：
  - `PlaybackSession` 控制接口全异步非阻塞化（`openAsync` / `closeAsync` / `setVisible` 短路与异步化）；
  - `MultiPaneController` 贯彻全链路 `sessionGeneration` + `StreamEpoch` 栅栏与 `m_desiredPaused`；
  - 修复暂停 Seek 预览（`m_waitForLanding`）、去掉 `m_replayPending` 无限重试、统一音量/gain 量程；
  - `VsyncScheduler` 兜底间隔改为 `33 ms`，接入窗口 `visibilityChanged / isExposed` 最小化停视频保音频；
  - 按需拆分 `playback_session.cpp` 内部实现文件。
- **门禁**：
  - 控制面延迟测试：8 路及压测 32 路播放中，高频执行 `setLayout` / `closeAllPanes` / `openPane(replace)` / 连续 Seek，断言 GUI 主线程单次调用耗时 `< 4 ms`，无窗口冻结；
  - `tick / swap` 比率稳定在 `1.0 ± 0.1`；暂停拖 Seek 截图验证画面实时更新；最小化后解码帧率降为 0、音频持续无欠载。

### Phase 6：`libs/protocol` 默认转正与全量回归压测（3–4 天）
- **改动**：
  - CMake 与全部 Presets 将 `MYMEDIA_BUILD_PROTOCOL` 默认设为 `ON`，`IoContextPool` 接入 `ThreadManager(ProtocolIo)`；
  - 补齐协议栈生产缺口：RTSP/HTTP Digest 鉴权、RTMP Aggregate(22)、EOF/正常关闭与异常断线区分、HTTPS/HLS 自动回落 FFmpeg（走 `DemuxElasticGroup`）、Linux loopback 编译兼容；
  - 将协议 22+ 项测试纳入默认 `fast` CTest 回归。
- **门禁**：
  - 全量 `fast` 测试（含协议与并发故障注入）100% 通过；
  - 8 路高质量场景（本地 4K/HEVC10 + 同源/多源直播）长稳通过；
  - 可配 `N = 16 / 32 / 64` 压测报告输出真实 FPS、线程峰值、RAM/VRAM 曲线，无死锁、无泄漏。

### Phase 7：界面可视化交互功能与卡顿阻塞自动化测试（1–2 天）
- **改动**：
  - 新增真实完整 QML 可视窗口交互自动化测试套件 `tests/apps/player_qt6/case_ui_visual_interaction.cpp`（独立目标 `mymedia_qt6_ui_visual_tests`，接入 CTest 并打上独立 `ui` 标签，支持一键 `ctest -L ui` 回归，同时不拖慢离屏 `fast` 套件）；
  - 直接加载完整 `Main.qml` 真实 D3D11 窗口，通过稳定 `objectName` 查找真实控件，使用 `QTest` 注入真实鼠标点击、进度条与音量滑块连续拖拽、键盘快捷键、宫格布局切换（1/4/9/16）、双击缩放、打开/切源/单关/全关、最小化与还原等操作；
  - 内置三类防卡顿/防阻塞/防花屏自动化探针：
    1. **GUI 主线程心跳看门狗（Stall Detector）**：独立监控线程 + 10 ms GUI 事件循环心跳，全程统计 `maxEventLoopStallMs` 与 `p99EventLoopDelayMs`，任一真实交互期间主线程卡顿超过阈值（如 `> 50 ms`）即判失败并打印对应交互步骤；
    2. **渲染线程帧交换监控**：采集操作界面期间 `frameSwapped` 间隔（`maxSwapGapMs` / `p99SwapGapMs`）与 `tick / swap` 比率；
    3. **可视化像素与状态自检**：结合 `QQuickWindow::grabWindow()` 校验每格非黑屏、无底部绿边、暂停拖 Seek 画面实时变化、音量与 Gain Boost 无跳变、最小化停视频保音频、关闭后画面清空且 `outstandingLeases == 0`；支持可选环境变量导出关键操作截图用于人工视觉留证；
  - 附带完整打包产物 `mymedia_player_qt6.exe` 真进程启动、加载多路与干净退出黑盒冒烟测试。
- **门禁**：
  - `ctest --preset mingw64-laptop-debug -L ui --output-on-failure` 真机桌面 100% 通过，全流程无 GUI 主线程假死、无渲染黑屏/花屏、无残留租约或进程泄漏。

---

## 6. 编码与测试规范要求（对齐 `AGENTS.md`）

1. **代码风格**：头文件统一 `#ifndef MYMEDIA_<MODULE>_<FILENAME>_H`；类/内部 `Impl` 成员统一 `m_` 前缀，公开纯数据 DTO 字段无前缀；变量优先 `{}` 初始化；具名 `constexpr` 常量（`kPascalCase`）替代魔法数字；显式类型优先于 `auto`；禁止裸 `new/delete` 与裸 `std::thread`；代码中不使用中文字符串（多语言走配置映射，仅注释可用中文）。
2. **测试目录对齐**：
   - `libs/engine/src/thread_manager.*` → `tests/libs/engine/case_thread_manager.cpp`
   - `libs/engine/src/demux_elastic_group.*` → `tests/libs/engine/case_demux_elastic_group.cpp`
   - `libs/engine/src/resource_monitor.*` → `tests/libs/engine/case_resource_monitor.cpp`
   - 跨模块并发与乐观 UI 压测 → `tests/integration/` 与 `tests/apps/player_qt6/`。
3. **Git 提交**：按 Phase 小步提交，中文 commit 信息符合规范，每步提交后保证干净工作树可直接构建与通过 `fast` 回归。
