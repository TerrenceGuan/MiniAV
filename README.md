# MiniAV

MiniAV 是一个使用 C++17、FFmpeg API 和 SDL2 实现的本地音视频播放器。程序直接调用
FFmpeg 库完成解封装、解码和音频重采样，并通过 SDL2 输出音频和视频，不依赖
`ffplay` 子进程执行播放。

## 项目状态

已经实现：

- 音视频文件、纯音频文件和纯视频文件播放；
- Demux、音频解码、视频解码、音频输出和视频渲染多线程管线；
- Packet、Frame 和 PCM 有界队列，以及高低水位背压；
- Audio Master Clock 和视频等待、渲染、丢帧策略；
- Pause、Resume、Seek、Stop 和正常 EOF 排空；
- Seek 后的 Decoder、Resampler、Clock、SDL Queue 重置与旧数据隔离；
- 线程错误传播、退出原因汇总和 worker 回收；
- 命令行退出码、自动化测试和诊断脚本。

功能限制：

- SDL 窗口关闭事件尚未直接映射为播放管线的 Stop；
- 命令行暂不提供交互式暂停、恢复和跳转控制；
- 不支持网络流、直播、字幕、硬件解码和 WebRTC；
- 队列字节数是媒体 payload 的估算值，不等同于进程实际内存占用。

## 获取源码

安装 Git 后，在终端执行：

```bash
git clone <repository-url> MiniAV
cd MiniAV
```

将 `<repository-url>` 替换为仓库的 HTTPS 或 SSH 地址。也可以下载源码压缩包并进入解压后的
`MiniAV` 目录。

## Windows 部署

推荐使用 64 位 MSYS2 UCRT64 工具链。

### 1. 安装依赖

安装 MSYS2 后打开 **MSYS2 UCRT64** 终端。先更新软件包数据库和基础组件：

```bash
pacman -Syu
```

如果终端提示关闭窗口，请重新打开 UCRT64 终端并再次执行 `pacman -Syu`。随后安装构建和运行依赖：

```bash
pacman -S --needed \
  git \
  mingw-w64-ucrt-x86_64-toolchain \
  mingw-w64-ucrt-x86_64-cmake \
  mingw-w64-ucrt-x86_64-ninja \
  mingw-w64-ucrt-x86_64-pkgconf \
  mingw-w64-ucrt-x86_64-ffmpeg \
  mingw-w64-ucrt-x86_64-SDL2
```

确认关键依赖能够被找到：

```bash
cmake --version
pkg-config --modversion libavformat
pkg-config --modversion sdl2
ffmpeg -version
```

### 2. 配置和构建

在 `MiniAV` 仓库根目录执行：

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

生成的播放器为 `build/miniav_probe.exe`。

### 3. 测试和运行

```bash
ctest --test-dir build --output-on-failure
./build/miniav_probe.exe "samples/Test96.mp4"
```

建议直接在 UCRT64 终端运行，这样 FFmpeg 和 SDL2 的 DLL 已经位于 `PATH`。如果要从
PowerShell 启动，需要先加入 UCRT64 运行库目录；MSYS2 安装在默认位置时可执行：

```powershell
$env:Path = "C:\msys64\ucrt64\bin;$env:Path"
./build/miniav_probe.exe "samples/Test96.mp4"
```

## Ubuntu / Debian 部署

安装依赖：

```bash
sudo apt update
sudo apt install -y \
  git build-essential cmake ninja-build pkg-config ffmpeg \
  libavformat-dev libavcodec-dev libavutil-dev \
  libswscale-dev libswresample-dev libsdl2-dev
```

配置、构建、测试并运行：

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
./build/miniav_probe "samples/Test96.mp4"
```

Linux 构建需要可用的图形会话和音频设备才能进行真实播放。在无桌面的 CI 环境中，可以只执行
构建和不依赖真实显示设备的测试。

## 命令行用法

```text
miniav_probe <media-file>
miniav_probe -h
miniav_probe --help
miniav_probe --version
```

示例：

```bash
./build/miniav_probe.exe "path/to/media-file.mp4"
```

文件路径包含空格时需要使用引号。相对路径按程序启动时的工作目录解析。

### 退出码

| 退出码 | 含义 |
| ---: | --- |
| `0` | 正常播放结束，或成功显示帮助、版本信息 |
| `2` | 参数数量错误或未知选项 |
| `3` | 输入路径不存在或无法检查 |
| `4` | 媒体文件无法打开 |
| `5` | Decoder 初始化失败 |
| `6` | 播放管线启动失败 |
| `7` | 播放过程中发生错误 |

## 自动验证

Windows PowerShell 可以使用仓库内的验证脚本完成配置、构建、测试和样本播放：

```powershell
./tools/Verify.ps1 -Configuration Debug
./tools/Verify.ps1 -Configuration Release
```

只执行构建和测试时添加 `-SkipSmoke`：

```powershell
./tools/Verify.ps1 -Configuration Release -SkipSmoke
```

测试覆盖队列契约与背压、播放状态、时钟与同步、并发日志、单流媒体、损坏媒体、
生命周期组合和命令行行为。

## 常见问题

### CMake 找不到 FFmpeg 或 SDL2

在 Windows 上确认使用的是 **MSYS2 UCRT64** 终端，而不是 MSYS 或 MINGW64 终端，并检查：

```bash
which cmake
which pkg-config
pkg-config --libs libavformat sdl2
```

这些命令应解析到 UCRT64 环境中的程序和库。

### Windows 提示缺少 DLL

在 UCRT64 终端运行播放器，或者把 `C:\msys64\ucrt64\bin` 加入启动进程的 `PATH`。

### CTest 找不到 ffmpeg

测试会调用 `ffmpeg` 生成派生测试媒体。确认 `ffmpeg -version` 能在同一个终端中成功执行，
然后重新运行 CMake 配置。

### 播放器没有画面或声音

确认系统存在可用的显示和音频设备，并检查输入文件能否被 `ffmpeg -i <media-file>` 正常识别。

## 目录结构

```text
.github/workflows/       Windows UCRT64 持续集成
cmake/                   测试媒体生成与 CLI 检查脚本
samples/                 验证样本
src/App/                 命令行入口
src/Audio/               音频输出
src/Clock/               播放时钟
src/Decoder/             音视频解码与音频重采样
src/Media/               媒体读取与辅助函数
src/Pipeline/            播放管线与线程协作
src/Queue/               Packet、Frame 和 PCM 队列
src/Sync/                视频同步策略
src/Tests/               单元测试与集成测试
src/Video/               视频输出
tools/                   验证与诊断脚本
```
