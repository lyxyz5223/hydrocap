# 氢录 Hydrocap

**氢录，轻巧 · 流畅 · 即录。**

Hydrocap, Light. Smooth. Instant.

氢录是一款轻巧、方便、易上手的 Windows 录屏软件，提供图形界面和命令行两种使用方式。它支持录制整个屏幕、指定区域或单个窗口，可以采集麦克风和系统声音，并内置自动鼠标跟踪放大、按键显示等剪辑效果，让制作视频更轻松。软件支持快捷键截屏和快捷键录屏，提供类似 QQ 的截屏、录屏体验（完善中）。

## 主要功能

- **屏幕录制**：支持整屏、区域和窗口录制，可设置分辨率、帧率、画质和保存目录。窗口被遮挡或缩放时仍可正常录制。
- **快捷键截屏与录屏**：支持全局快捷键截屏和快速录屏，可在设置中修改快捷键。
- **音频录制**：支持不录音、仅麦克风、仅系统声音，以及麦克风与系统声音混合。混合后的音频保存为一条音轨。
- **录制辅助**：支持倒计时、悬浮控制条、鼠标光标、点击高亮和摄像头画中画。
- **截图与标注**：录制过程中可以截图，也可以打开标注工具，在屏幕上使用画笔、高亮、矩形、箭头和橡皮。标注内容会写入最终视频。
- **播放与剪辑**：内置播放器支持播放、暂停、拖动、音量调节、静音、0.5 至 2 倍速播放和全屏。可以对视频裁剪首尾、按时间点拆分或多段合并。剪辑时支持自动鼠标跟踪放大、按键显示、圆圈聚焦、区域马赛克、点击闪光和文字标注等效果。
- **字幕**：支持编辑、导入和导出 SRT 字幕，并将字幕烧录到视频中。可以使用 Whisper 模型将音轨识别为字幕，也可以把输入的文字通过系统语音合成后混入原声。
- **界面与配置**：提供简洁和高级两种主界面模式，录制参数会自动保存并在下次启动时恢复。

## 运行要求

- Windows 10 1809 或更高版本、Windows 11，64 位系统。
- 图形界面程序为 `wpsrecorder.exe`，命令行程序为 `wpsrecorder_cli.exe`。

## 使用方法

### 图形界面

1. 启动 `wpsrecorder.exe`。默认为简洁模式，可以在「设置」中选择录制模式、分辨率、倒计时和视频格式等，也可以切换到高级模式调整录制源、帧率、码率、音源、光标、编码方式、点击高亮和输出模板等参数。
2. 区域或窗口录制时，先点「选择」框选录制区域或选择窗口；整屏录制不需要选择。
3. 点「开始录制」。倒计时结束并完成准备后开始录制，录制过程中可以暂停、继续、截图或打开标注工具。
4. 点「停止」后，程序在后台完成文件收尾。成品默认保存在系统视频目录下的 `wpsrecorder` 文件夹中，保存目录可以在设置中修改。
5. 点「录制历史」打开播放器，双击列表中的文件即可播放。播放器中可以打开「字幕」和「剪辑」面板完成相应操作。

界面设置保存在 `%LOCALAPPDATA%\wpsrec\wpsrecorder\settings.ini`，这是一个标准 INI 文件。

### 命令行

| 命令                   | 说明                                |
| -------------------- | --------------------------------- |
| `--record`           | 在前台录制，可指定时长；未指定时长时录制到按 Ctrl+C 停止。 |
| `--start` / `--stop` | 在后台开始录制，以及停止后台录制并保存文件。            |
| `--status`           | 输出当前录制状态，结果为一行 JSON。              |
| `--recover`          | 处理上次异常退出留下的 `.part` 文件。           |
| `--trim`             | 裁剪视频的首尾。                          |
| `--split`            | 在指定时间点拆分视频。                       |
| `--join`             | 按输入顺序合并多段视频。                      |
| `--version`          | 显示版本号。                            |

常用示例：

```bat
wpsrecorder_cli.exe --record --duration 10 --output out.mp4 --res 1280x720 --fps 30 --encoder auto
wpsrecorder_cli.exe --start --output bg.mp4
wpsrecorder_cli.exe --status
wpsrecorder_cli.exe --stop
wpsrecorder_cli.exe --recover --dir out
wpsrecorder_cli.exe --trim --input a.mp4 --begin 1:30 --end 2:00 --output b.mp4
wpsrecorder_cli.exe --split --input a.mp4 --at 2:00 --at 4:00 --out-dir parts
wpsrecorder_cli.exe --join --input parts/a_part1.mp4 --input parts/a_part2.mp4 --output c.mp4
```

说明：

- 命令的结果路径写入标准输出，日志和错误信息写入标准错误输出。
- `--recover` 默认在遇到冲突时保留原文件并报告；`--rename` 会将恢复出的文件改名，`--overwrite` 会先备份已有成品，`--discard` 会删除冲突的 `.part` 文件。
- `--trim`、`--split`、`--join` 的时间可以写成秒数、`分:秒` 或 `时:分:秒.毫秒`，例如 `90`、`1:30`、`0:01:30.500`。
- 剪辑命令不会覆盖已存在的输出文件。合并时要求各段文件的流参数一致，否则会报错，不会自动重新编码。
- `--encoder` 可选 `auto`、`software` 或 `hardware`，默认为 `auto`。

`--status` 输出示例：

```json
{"state":"recording","duration_sec":12,"frames_written":360,"avg_fps":30.0,"mem_mb":512,"cpu_pct":18,"paused":false,"dropped_frames":0,"output":"out.mp4"}
```

| 退出码 | 含义                      |
| --- | ----------------------- |
| 0   | 成功                      |
| 1   | 未归类的内部错误                |
| 2   | 参数错误                    |
| 3   | 设备不可用或被占用               |
| 4   | 输出失败，例如不支持的容器、编码失败或写入失败 |
| 5   | 状态冲突，例如已有录制正在进行或输出文件已存在 |
| 130 | 被 Ctrl+C 中断，已写入的内容已保存   |

## 开发

### 项目结构

```
include/wpsrec/   公共接口（C++20 头文件，不依赖第三方库）
src/capture/      屏幕、系统声音和麦克风采集
src/codec/        音视频编码
src/mux/          容器封装、重封装，以及剪辑和转码后端
src/session/      录制会话与输出路径处理
src/cli/          命令行程序
src/gui/          图形界面
src/ipc/          进程间通信、状态文件和录制锁
tests/            单元测试、契约测试和各模块测试
scripts/          构建与打包脚本
docs/             设计与实现文档
```

公共接口位于 `include/wpsrec/`，不包含 Qt、FFmpeg 或 Windows 头文件。录制、编码、封装等模块通过抽象接口连接，时间统一使用纳秒，错误通过 `WpsRecStatus` 和 `WpsRecResult` 返回。

### 构建

开发环境需要：

- Windows x64，支持 C++20 的 Visual Studio 2022（MSVC 19.3x）或 GCC 13+ / Clang 16+。
- CMake 3.20 或更高版本，以及 Ninja。
- FFmpeg 开发包，包含头文件、库文件；使用共享版时还需要 DLL。
- Qt6，包含 Widgets、Multimedia、MultimediaWidgets 和 Svg 组件。
- GoogleTest。配置时可使用 `-DWPSREC_FETCH_GTEST=ON` 下载，或使用本地的 `third_party/googletest-1.15.2`。

在 Windows 上，构建脚本会自动加载 Visual Studio 环境：

```bat
scripts\build.bat
scripts\build.bat Release
scripts\build.bat Debug --no-gui
```

默认构建包含 FFmpeg 支持、命令行程序、图形界面和全部测试。`--no-gui` 只构建内核和测试。FFmpeg 和 Qt6 的目录可以通过 `--ffmpeg <目录>`、`--qt <目录>` 传入，也可以通过环境变量 `WPSREC_FFMPEG_ROOT`、`WPSREC_QT_ROOT` 指定；未指定时依次查找项目内的 `third_party\ffmpeg` 和 `third_party\Qt6`。

构建产物位于 `build` 目录，图形界面程序为 `build\src\gui\wpsrecorder.exe`，命令行程序为 `build\src\cli\wpsrecorder_cli.exe`。运行测试：

```bat
cd build
ctest --output-on-failure
```

测试需要串行运行，不要添加 `-j`。手工配置 CMake 时，`WPSREC_WITH_FFMPEG` 和 `WPSREC_BUILD_GUI` 默认关闭，需要显式开启；使用 `scripts\build.bat` 时会自动开启。

### 打包

使用 `scripts\package.ps1` 生成免安装压缩包和 NSIS 安装包：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\package.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\package.ps1 -Layout separate -Components gui
```

默认生成同时包含图形界面和命令行程序的压缩包与安装包。`-Layout separate` 将两者分开打包，`-Components gui` 或 `-Components cli` 只打包其中一个组件。产物位于 `pack\` 目录。

### 文档

| 文档                                    | 内容                      |
| ------------------------------------- | ----------------------- |
| [需求分析](docs/01-需求分析.md)               | 功能需求、验收标准和里程碑           |
| [设计思路](docs/02-设计思路.md)               | 架构、线程模型、关键决策和打包设计       |
| [接口与模块设计](docs/03-接口与模块设计.md)         | 接口、数据类型、依赖规则和命名约定       |
| [采集模块实现](docs/04-采集模块实现.md)           | 屏幕与音频采集的实现和测试           |
| [封装模块实现](docs/05-封装模块实现.md)           | 容器封装、重封装和错误处理           |
| [编码模块实现](docs/06-编码模块实现.md)           | 音视频编码后端、时间戳和回读测试        |
| [会话模块实现](docs/07-会话模块实现.md)           | 录制流程、停止顺序、`.part` 收尾和恢复 |
| [代码评审记录](docs/08-代码评审记录.md)           | 多轮评审的问题、修复和验证           |
| [剪辑预览硬解帧缓冲排查](docs/09-剪辑预览硬解帧缓冲排查.md) | 剪辑预览中硬件解码帧缓冲问题的排查记录     |

## 许可证

本项目源代码采用 GNU General Public License v3.0 许可，完整条款见 [LICENSE](LICENSE)。程序使用和分发的 Qt、FFmpeg 等第三方组件分别遵循各自的许可证。
