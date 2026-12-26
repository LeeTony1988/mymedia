# MyMedia 演进路线图与架构基线

## 技术栈基线（已确认）

- **仓库**：独立 Git 仓库 `D:\learnspace\git\mymedia`
- **语言标准**：C++17
- **构建系统**：CMake 3.28+ / Ninja Multi-Config / `CMakePresets.json` + `CMakeUserPresets.json`
- **编译器**：MinGW64 GCC 14.2（兼容 MSVC / Linux GCC 预设结构）
- **核心依赖**：
  - 媒体引擎：FFmpeg（`D:/learnspace/FFmpeg/build`）
  - 音频与原型显示：SDL2（`D:/learnspace/SDL2-2.32.4/installed`）
  - 现代 UI（M4 起）：Qt6（`D:/Qt/6.12.1/mingw_64`）
  - 日志：spdlog（`D:/learnspace/spdlog/installed`）
  - 单元测试：GoogleTest（`D:/learnspace/googletest-1.17.0/installed_mingw`）

## 协作原则

每个里程碑严格按 **设计讨论 → 架构拍板 → 最小实现与测试验证 → 复盘** 推进，所有核心模块边界和数据结构由架构负责人确认后再编码。

## 里程碑规划

| 阶段 | 状态 | 目标 |
| :--- | :---: | :--- |
| **M0：工程骨架** | 已完成 | 搭建参考 xmedia 风格的独立 CMake/Presets 目录结构，打通 FFmpeg/SDL2/spdlog/GTest 编译与测试 |
| **M1：最小可播原型** | 已完成 | 单路本地文件解封装 + 软解音视频 + 最简音画同步 + SDL2 画面与声音输出 |
| **M2：完整单路点播** | 待讨论 | 暂停/恢复、Seek、倍速、代次（Epoch）控制、队列刷新与时钟重置 |
| **M3：分层与解耦** | 待讨论 | 提炼 `libs/backends/audio_sdl`，复用 M1 的三层架构和静态/DLL 双模式 |
| **M4：Qt6 RHI 与硬解** | 待讨论 | Qt6 Quick/RHI 前端、YUV 着色器、D3D11VA 硬解零拷贝与回退、字幕 |
| **M5：多路与实时混音** | 待讨论 | 多实例会话、1/4/9/16 分屏、RT-Safe 无锁音频路由/混音/保调变速 |
| **M6：网络流与直播** | 待讨论 | 网络源超时/重连/取消、`SourceManager` 单飞复用、`LiveStreamHub` 1→N 扇出、无转码直录 |
| **M7：自研协议（可选）** | 待讨论 | Boost.Asio RTMP 客户端/服务端与协议源工厂动态切换 |


## M1 实现与验证

> 详细架构图、线程数据流与 FFmpeg 隔离设计见 [architecture_m1.md](architecture_m1.md)。

| 层次 | 职责 |
| :--- | :--- |
| `libs/base` | 集中管理跨 DLL 的 spdlog 日志实例，提供状态码和支持 EOF、取消的有界队列 |
| `libs/engine` | 对外（`include/`）暴露零 FFmpeg 的媒体数据、输出接口、`Player` 与 `VideoConverter`；对内（`src/`，`mymedia_engine_internal`）以 FFmpeg RAII 轻封装实现时钟、解封装、音视频软解、音频重采样并调度播放线程 |
| `apps/player_sdl` | 零 FFmpeg 依赖；主线程刷新单帧邮箱，原生显示 IYUV/NV12，其他格式按需转换。SDL2 回调输出 48 kHz 双声道 S16 PCM |

音视频文件使用解封装、视频解码、音频解码、视频呈现四个线程。以音频回调时钟为主，音频尚未启动或纯视频时使用单调外部时钟。正常结束时排空解码器、重采样器和 PCM 缓冲，主动停止时先取消所有阻塞操作再回收线程。

使用 `mymedia_player_sdl <media_file> [--max-duration-ms 3000]` 播放本地文件，按 Esc 或关闭窗口退出。测试在构建目录下临时调用带 libx264 和 AAC 编码器的 `ffmpeg` 生成样片，退出时删除样片。可分别使用 `mingw64-laptop-debug` 和 `mingw64-laptop-static-debug` 运行构建和 CTest。
