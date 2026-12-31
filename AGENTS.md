# 开发约定
- 代码中不使用中文, 仅注释可以使用中文, 所以需要多语言支持的地方, 都通过多语言配置模块进行映射以便一键切换
- 现代 C++ 开发, 尽量使用智能指针进行内存管理, 避免内存泄漏, 代码禁止直接使用 `new/delete` 关键字
- 头文件保护统一使用 `#ifndef / #define / #endif`，禁止使用 `#pragma once`；保护宏命名统一采用 `MYMEDIA_<MODULE>_<FILENAME>_H` 格式
- 类成员变量（包括内部 `Impl` 与测试辅助类）统一使用 `m_` 前缀风格（例如 `m_impl`、`m_mutex`）；公开纯数据 DTO `struct` 字段保持无前缀
- 一般情况下需要明确写出类型信息而不是 `auto`, 其余情况类似于 `auto x = std::make_shared<类型>` 这种可以直观看出类型信息时或者处理复杂长串模板类型时能使用 `auto` 关键字简化代码
- 变量初始化优先使用 `{}` 方式而不是赋值
- 禁止在代码中散落无语义的魔法数字（如队列容量、同步与丢帧阈值、超时、缓冲区大小、默认音视频参数、退出码等），统一替换为语义明确的 `constexpr` 具名常量（命名采用 `kPascalCase` 风格，头文件使用 `inline constexpr`，源文件放在匿名命名空间，类内使用 `static constexpr`），或复用第三方库既有命名常量（如 `AV_SAMPLE_FMT_NONE`），优先使用 `constexpr` 而非 `#define` 宏

# 测试约定
- 所有测试代码均放在 `tests` 目录
- `tests` 下的目录结构与实际业务代码的功能目录保持一一对应，省略 `src/` 和 `include/` 壳层（例如 `libs/engine/src/audio/` 对应 `tests/libs/engine/audio/`，`apps/player_sdl/` 对应 `tests/apps/player_sdl/`）；跨模块集成测试放在 `tests/integration/`
- 每个模块的单元测试源文件均采用 `case_<模块名>.cpp` 的方式命名（使用 GoogleTest）
- 主单元测试采用全仓单可执行目标 `mymedia_tests`（入口为 `tests/main.cpp`），运行时默认直接读取 `tests/cases_config.txt` 设置 GoogleTest filter（支持 `//` 和 `#` 注释，修改过滤配置无需重新编译）
- 命令行显式传入 `--gtest_filter` 时优先级高于 `tests/cases_config.txt`；CTest 默认传入 `--gtest_filter=*` 执行全量回归测试
- Windows 下运行 `mymedia_tests.exe`（尤其是真实桌面 D3D11 / Qt Quick 用例）**禁止在裸 shell 中直接启动可执行文件**（缺少 CTest 注入的 Qt 插件与第三方 DLL `PATH` 会触发 `0xC0000602` fail-fast 或依赖加载失败），统一使用 `scripts/run_desktop_tests.ps1` 或 `ctest`：
  - 真实桌面 D3D11 定向测试：`pwsh -File scripts/run_desktop_tests.ps1 -Filter "D3D11ZeroCopyTest.*"`
  - 开启 D3D11 Debug Layer + InfoQueue 诊断：`pwsh -File scripts/run_desktop_tests.ps1 -Filter "D3D11ZeroCopyTest.DesktopContinuousPlaybackSeekCapturesDebugLayerDiagnostics" -D3D11Debug`
  - 离屏快速单测：`pwsh -File scripts/run_desktop_tests.ps1 -Platform offscreen -Backend null -Filter "EpochFenceTest.*"`
  - 运行完整 Qt UI 门禁套件：`pwsh -File scripts/run_desktop_tests.ps1 -UiSuite`（等价于 `ctest --test-dir build/mingw64-laptop -C Debug -L ui --output-on-failure --no-tests=error`）
  - 如使用非默认构建目录或 Release 配置，可附加 `-BuildDir <path> -Config Release`；其余参数会透传给 `mymedia_tests.exe`（或 `ctest`）
  - 运行完整桌面 D3D11 回归套件：`pwsh -File scripts/run_desktop_tests.ps1 -D3D11Suite`；追加 `-D3D11Debug` 可开启 Debug Layer。
  - 两个套件开关互斥，不能与 `-Filter`、`-Platform`、`-Backend` 混用。真实桌面测试需保持 Windows 桌面解锁。连续 seek 用例需要 `MYMEDIA_D3D11_SEEK_MEDIA` 或 `build/core-jank-media/jank_1080p30_h264.mp4`，运行后应核对跳过项。

# git
- commit 信息使用中文，且需要符合 commit 规范
