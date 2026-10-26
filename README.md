# MiniAV

MiniAV 是一个用 C++17、FFmpeg API、SDL2 和 Dear ImGui 编写的 Windows
桌面音视频播放器。它直接完成解封装、解码、音频重采样、音视频同步与渲染，
不启动 `ffplay` 等外部播放器进程。

![MiniAV 播放器界面](docs/images/miniav-player.png)

## 功能

- 图形界面打开本地媒体文件或静态 HTTP/1.1 Range 视频 URL；本地路径支持中文、空格和 Unicode；
- 播放、暂停、恢复、停止和拖动进度条跳转；
- 运行时音量调节；
- 视频画面、播放状态、时长、分辨率、采样率和编码信息显示；
- 音视频文件、纯音频文件和纯视频文件播放；
- Audio Master Clock、视频等待/渲染/丢帧策略；
- 有界 Packet、Frame、PCM 队列与高低水位背压；
- Seek 后解码器、重采样器、时钟、SDL 队列重置与旧数据隔离；
- 异步 GUI 命令、错误传播、EOF 排空、线程退出与资源回收。

## 直接运行 Windows 便携版

1. 下载 `MiniAV-0.1.0-windows-x64.zip` 并完整解压。
2. 双击 `MiniAV.exe`。
3. 点击 **Browse** 选择本地媒体，再点击包中对应的打开按钮。

仓库现有 `0.1.0` ZIP 生成于网络功能加入之前，不能用于验证本页所述的新网络能力。
网络演示请使用当前源码构建出的 `MiniAV.exe`；本轮没有重新生成网络版便携包。

HTTP 视频须由服务器提供有效的 Range 响应。网络读取经 WinHTTP 和固定容量缓冲进入
自定义 FFmpeg AVIO；本地文件也经同一 AVIO 接口读取。当前不支持 `https://`、
HLS/DASH、直播或在播放时替换内容的资源。播放器的 Stop 可以取消等待中的网络请求。

网络资源要求、逐步演示、参数、排错及实测边界见
[网络点播使用与能力边界说明书](docs/NETWORK_GUIDE.md)。网络数据只缓存于内存，不保存为下载文件。

ZIP 已包含 MiniAV、SDL2、LGPL-only FFmpeg 共享库、GCC 运行库、许可证材料
和演示素材 `BeatTest.mp4`，目标机器不需要安装 MSYS2、编译器或 FFmpeg。

支持 Windows 10/11 x64。程序未签名，Windows 首次运行时可能显示 SmartScreen 提示。

## 从源码构建

### Windows 10/11 x64

安装 MSYS2 后，在 **MSYS2 UCRT64** 终端执行：

```bash
pacman -Syu
pacman -S --needed \
  git \
  make diffutils \
  mingw-w64-ucrt-x86_64-toolchain \
  mingw-w64-ucrt-x86_64-cmake \
  mingw-w64-ucrt-x86_64-ninja \
  mingw-w64-ucrt-x86_64-pkgconf \
  mingw-w64-ucrt-x86_64-nasm \
  mingw-w64-ucrt-x86_64-ffmpeg \
  mingw-w64-ucrt-x86_64-SDL2

cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
./build/MiniAV.exe
```

源码可以通过 GitHub 页面右上角的 **Code** 按钮复制仓库地址后克隆，也可以下载
Source code ZIP。开发构建使用 MSYS2 FFmpeg；公开便携包由下面的独立 LGPL 构建流程
生成。

## 生成 Windows 便携包

以下命令在仓库根目录的 PowerShell 中运行。第一步从 FFmpeg 官方站点下载固定版本
源码，校验 SHA-256，并构建禁用 GPL/nonfree 的共享库：

```powershell
./tools/Build-LgplFfmpeg.ps1
./tools/Build-Portable.ps1
```

输出为：

```text
artifacts/MiniAV-0.1.0-windows-x64/
artifacts/MiniAV-0.1.0-windows-x64.zip
```

`Build-Portable.ps1` 会递归收集非系统 DLL、写入文件哈希、在隔离后的 `PATH`
中完成一次 GUI 播放冒烟验证，再生成 ZIP。如果 FFmpeg 构建信息没有明确记录
`CONFIG_GPL=0`、`CONFIG_NONFREE=0` 和 `CONFIG_VERSION3=0`，脚本会拒绝打包。

## 自动验证

开发环境中的完整验证：

```powershell
./tools/Verify.ps1 -Configuration Debug
./tools/Verify.ps1 -Configuration Release
```

CTest 覆盖队列契约
与背压、播放器状态、控制器、SDL 音频设备时钟、音视频同步、Seek、单流与损坏媒体、
GUI 视频帧交接、音量、并发关闭、错误恢复、正常 EOF、CLI 行为以及 Windows Unicode
路径转换，并包含 WinHTTP Range、重试、取消、网络 seek 与 AVIO 播放验证。
GitHub Actions 在 Windows UCRT64 环境中自动配置、构建并运行 CTest。

公开上传前的仓库检查：

```powershell
./tools/Check-Repository.ps1
```

## 架构

```mermaid
flowchart LR
    GUI[Dear ImGui GUI] --> Controller[AsyncPlayerController]
    Controller --> Pipeline[MediaPipeline]
    Pipeline --> Source[File / WinHTTP Range 数据源]
    Source --> AVIO[自定义 FFmpeg AVIO]
    AVIO --> Demux[FFmpeg Demux]
    Demux --> APQ[Audio Packet Queue]
    Demux --> VPQ[Video Packet Queue]
    APQ --> ADec[Audio Decode + Resample]
    VPQ --> VDec[Video Decode]
    ADec --> PCM[Bounded PCM Queue]
    PCM --> SDL[SDL2 Audio]
    SDL --> Clock[Audio Master Clock]
    VDec --> Sync[Video Sync]
    Clock --> Sync
    Sync --> Mailbox[GUI Frame Mailbox]
    Mailbox --> Render[SDL Renderer]
```

主要目录：

| 路径 | 内容 |
| --- | --- |
| `src/App/` | GUI 与 CLI 入口 |
| `src/Player/` | 异步控制器、命令状态与播放器快照 |
| `src/Pipeline/` | 播放会话、worker、控制与诊断 |
| `src/Decoder/` | 音视频解码与音频重采样 |
| `src/Queue/` | 有界队列、背压和指标 |
| `src/Clock/`, `src/Sync/` | 主时钟与视频同步策略 |
| `src/Audio/`, `src/Video/` | SDL 音频、视频输出和 GUI 帧交接 |
| `src/Tests/` | 单元、集成、并发与回归测试 |
| `tools/` | 验证、诊断、发布构建和隐私扫描脚本 |

## 当前限制

- HTTP 仅支持静态、提供 Range 的 `http://` 资源；不支持 HTTPS、直播或 WebRTC；
- 网络缓存不落盘；低带宽下的流畅度仍有未关闭问题，不能承诺1×平均码率下零卡顿；
- 不渲染字幕，也不提供音轨/字幕轨选择；
- 使用软件解码，没有硬件解码；
- 没有播放列表、倍速、全屏快捷键和拖放打开；
- Windows 便携包尚未进行代码签名；

## 许可证

MiniAV 源码使用 [MIT License](LICENSE)。第三方组件及 Windows 便携包的具体
许可证、版本、来源和构建方式见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)
与 `licenses/`。发布用 FFmpeg 是 LGPL 2.1+ 共享库构建，不包含 GPL 或 nonfree
组件。
