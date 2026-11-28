# wpsrec — 录屏工具的接口层、采集实现与测试

C++20 / CMake 工程。当前进度：**接口层 + 屏幕采集（GDI 视频）+ WASAPI 音频采集（回环/麦克风）
+ 音频设备枚举（麦克风与系统回放端点，含友好名、默认标记、原生格式）+ 容器封装（libavformat）
+ 重封装（remux 流拷贝）+ 视频/AAC 编码（libavcodec）+ 会话编排（音画同文件，能 start/stop
出可播文件，音频作主时钟把两路首包对齐，录制写 `<目标名>.part` 并在停止时换封装成目标容器，
强杀后已写内容仍可播）+ CLI 入口（六个子命令、退出码、单行 JSON、后台录制的 worker + 命名管道 +
`session.json`、启动时给无冲突的残留 `.part` 收尾、`--recover` 按策略处理冲突）+ GUI 入口
（`wpsrecorder.exe`：参数面板、采集源预览、显示器/区域/窗口目标选择、开始/暂停/继续/停止、录制计时、
截图、状态提示、停止后定位文件与播放器页（播放/暂停、拖动、音量与静音、0.5×–2× 倍速、全屏，
空格/F11/Esc 与画面双击都能操作）；参数落盘、重启回填；窗口单实例、启动时收尾残留 `.part`、录制期间写 `session.json`
供 `--status` 读取；录制锁只在使用期间持有，空闲时 CLI 照常可用；录制时主窗口收起、悬浮条用
`WDA_EXCLUDEFROMCAPTURE` 排除出捕获；窗口录制按 `PrintWindow` 抓、被遮挡也能录；点击高亮按
`WH_MOUSE_LL` 记点击、逐帧合成光圈）已落地**。
`ctest` 405 条全绿，其中 GUI 84 条在 `tests/gui`（控制器 9 + 主窗口 22 + 参数映射 21 + 坐标换算 8 +
参数持久化 16 + 播放器 8），采集层新增窗口录制 11、点击高亮 11、鼠标钩子 6（见 `docs/02` §9.1）。
仍未做：`--audio mix` 混音、剪辑页（转码器与分段拼接器
都还没有实现），原因见 `docs/02` §7.4。

设计目标：录制（视频 / 音频）与编码（视频 / 音频）各自独立成模块，模块之间只通过抽象接口通信——
调用方拿到一个接口，看头文件注释就知道怎么用，**不需要读任何实现**。

```
wpsrecorder/
├─ CMakeLists.txt              接口库 + 可选实现层开关
├─ cmake/
│  ├─ wpsrecoptions.cmake      构建选项与警告策略
│  └─ wpsrecdependencies.cmake GoogleTest 查找 / 兼容性检查 / 可选依赖
├─ include/wpsrec/             公共接口（header-only，零第三方依赖）
│  ├─ core/                    wpsrecstatus.h、wpsrecresult.h
│  ├─ media/                   wpsrectimebase、wpsrecmediakind、wpsrecvideoformat、
│  │                           wpsrecaudioformat、wpsrecframebuffer、
│  │                           wpsrecvideoframe、wpsrecaudioframe、
│  │                           wpsrecencodedpacket、wpsreccodecparameters
│  ├─ config/                  wpsrecrecordingconfig.h（值对象）
│  └─ port/                    iwpsrecframesink、iwpsrecmediasource、
│                              iwpsrecencoder、iwpsrecmuxer、iwpsrecremuxer、iwpsrecclock、
│                              iwpsreclogger、iwpsrecdeviceenumerator、
│                              iwpsrecmediaprocessor、iwpsrecsession、
│                              iwpsrectranscoder、iwpsrecfactories
├─ src/                        实现层（只依赖 wpsrec::api + 平台 API）
│  ├─ session/                 会话编排（只依赖 wpsrec::api，不碰平台/FFmpeg）
│  │  ├─ wpsrecrecordingsession.*      IWpsRecRecordingSession 实现：装配顺序 / 停止序列 / 暂停续接 /
│  │  │                               `.part` 录制与收尾换封装
│  │  ├─ wpsrecpacketwriter.*          唯一写盘线程：两路编码包在此串行交给封装器
│  │  ├─ wpsrecdefaultsessionfactory.* 组合三个工厂，入口只拿这一个
│  │  └─ wpsrecoutputpath.*            文件名模板展开与重名去重
│  ├─ mux/                     容器封装（libavformat，FFmpeg 只在 .cpp 里出现）
│  │  ├─ wpsreclibavutil.h           共享工具：路径转 UTF-8、错误文本、错误码映射、容器名规范化
│  │  ├─ wpsreclibavmuxer.*        IWpsRecMuxer 实现：状态机 / movflags / 时间基换算 / 缓冲落盘参数
│  │  ├─ wpsreclibavremuxer.*      IWpsRecRemuxer 实现：流拷贝换封装，不解码、不重编码
│  │  └─ wpsreclibavmuxerfactory.*  工厂：容器能力校验、造封装器与重封装器
│  ├─ codec/                   编解码适配（libavcodec + libswscale + libswresample）
│  │  ├─ wpsreclibavvideoencoder.*  IWpsRecVideoEncoder 实现：后端探测 / sws 转换 / 编码循环
│  │  ├─ wpsreclibavaudioencoder.*  IWpsRecAudioEncoder 实现：swr 转换 / av_audio_fifo 攒帧 / 按采样数推 pts
│  │  └─ wpsreclibavencoderfactory.*  工厂：编码名校验（视频 + 音频，无原生 aac 时退到 aac_mf）
│  ├─ ipc/                     跨进程契约（GUI 与 CLI 共用，只有 Win32 + 标准库）
│  │  ├─ wpsreclijson.*             JSON 转义与取值（session.json 与 `--status` 共用一份）
│  │  ├─ wpsreclisessionfile.*      `%LOCALAPPDATA%\wpsrecorder\session.json` 写读删 + 进程存活判定
│  │  ├─ wpsreclipipe.*             命名管道一问一答（overlapped，可超时）
│  │  ├─ wpsrecliprocess.*          进程工作集与 CPU 采样
│  │  ├─ wpsrecrecoverypolicy.h     恢复策略枚举：keep / rename / overwrite / discard
│  │  ├─ wpsreclirecovery.*         按策略给残留 `.part` 收尾，含删源失败告警
│  │  └─ wpsreclisessionlock.*      两把具名锁：录制独占 / 窗口单实例（三态：拿到/被占/建不出）
│  ├─ runtime/                 组合根：认识"真实实现是哪几个"的唯一地方
│  │  └─ wpsrecruntime.*            装配采集 / 编码 / 封装 → `IWpsRecSessionFactory`
│  ├─ cli/                     命令行入口（S7 已完成）
│  │  ├─ wpsrecliparser.*           argv → 子命令 + 配置；`--res` 同时落成采集区域
│  │  ├─ wpsrecliexitcode.h         退出码的唯一来源：错误码 → 0/1/2/3/4/5/130
│  │  ├─ wpsreclistatusjson.*       `--status` 的一行紧凑 JSON（字段顺序固定，可追加）
│  │  ├─ wpsrecliworker.*           后台录制者：会话 + 状态刷新 + 管道应答
│  │  ├─ wpsreclicommands.*         六个子命令的实现与前置检查
│  │  └─ wpsrecmain.cpp             `wmain` → UTF-8 argv → 分派（`src/` 下文件名必须带前缀）
│  ├─ gui/                     图形入口（S7 完成，需求 B4 的四项；编成 wpsrec_gui 静态库 + 薄 exe）
│  │  ├─ wpsrecguimain.cpp          窗口单实例 → 装配后端 → 拿录制锁收尾残留 `.part` → 开窗
│  │  ├─ wpsrecmainwindow.*         界面与状态展示；控件 → `WpsRecRecordingConfig`
│  │  └─ wpsrecsessioncontroller.*  会话 + 世代号过滤排队回调 + 后台收尾 + `session.json` 刷新
│  └─ capture/                 屏幕采集
│     ├─ wpsrecscreengrabber.h      抓屏后端抽象（内部接口，不对外发布）
│     ├─ wpsrecgdiscreengrabber.*   GDI BitBlt 后端（含光标合成、DPI 感知）
│     ├─ wpsrecframepacer.*         定帧率节拍器（纯算术，可单测）
│     ├─ wpsrecdesktopvideosource.* IWpsRecVideoSource 实现：节奏 / pts / 停止语义
│     ├─ wpsrecsteadyclock.*        单调时钟
│     ├─ wpsrecwasapiaudiosource.*  IWpsRecAudioSource 实现：共享模式、回环/麦克风、按采样数推 pts
│     ├─ wpsrecwasapierrors.h       HRESULT → 错误码映射（枚举器与采集源共用一份）
│     ├─ wpsrecwindowsdeviceenumerator.* 显示器枚举 + WASAPI 端点枚举（麦克风 / 系统回放）
│     └─ wpsrecwindowssourcefactory.*    配置 → 采集源
├─ tools/
│  ├─ snapshot/                wpsrec_snapshot：真实抓屏验证（存 BMP / 测帧率）
│  ├─ file_lock/               wpsrec_file_lock：测试用的文件占用器。独立进程占住一个文件
│  │                           （不共享 delete，删除与改名都被拒），父进程一关它的 stdin
│  │                           就放开。恢复测试用它构造"源删不掉"
│  └─ record_probe/            wpsrec_record_probe：最小录制程序，"开始录然后等着被杀"，
│                              给强杀恢复用例（AC-22）当被测目标
├─ tests/
│  ├─ unit/                    teststatusresult / testtimebase / testmediatypes /
│  │                           testframes / testinterfacecontract /
│  │                           testpipelineflow / testheaderhygiene /
│  │                           testnamingconvention
│  ├─ capture/                 采集层测试（假后端 + 假时钟）：testframepacer、
│  │                           testdesktopvideosource、fakegrabber、testwasapiaudiosource（真设备）、
│  │                           testdeviceenumerator（真设备：端点 id 能被采集源直接用）
│  ├─ mux/                     封装层测试：状态机、mp4/mkv 落盘 + 回读、
│  │                           fastStart 的 moov 位置、分片、时间基换算、
│  │                           remux（包数与时间轴不变、毫秒舍入、拒绝分支）
│  ├─ codec/                   编码层测试：契约、拒绝分支、真码流编码后解码回读
│  ├─ session/                 会话层测试：行为与停止序列（替身）、写盘线程、输出路径、
│  │                           端到端产物（假源 + 真编码器 + 真封装器）、
│  │                           强杀后 `.part` 可播（testrecoverpart，真子进程）
│  ├─ cli/                     CLI 测试：testcliparser（25）、testclistatusjson（9）、
│  │                           testclirecovery（11，假封装器工厂；"源删不掉"那条用
│  │                           tools/file_lock 起一个独立进程占住文件）、
│  │                           testclisessionfile（8，前台记录/损坏文件/pid 溢出/INT64_MIN 边界）、
│  │                           testclipipe（7，一问一答、超时后仍可用、客户端半路消失后实例复位、
│  │                           服务端接了不回时按预算返回）、
│  │                           testcliworker（5，cmd 字段分派、嵌套 cmd 不误判、主循环退出条件）
│  ├─ contract/                videoencodercontract / muxercontract（可复用契约）
│  └─ fake/                    fakeclock / fakesources / fakeencoders / fakemuxer /
│                              fakesinks / fakesession / fakeeventlog（三线程共用的事件日志）
└─ scripts/build.bat           一键配置 + 构建 + 跑测试
```

> 文件命名规则：**全小写连写 + `wpsrec` 前缀**（接口文件为 `iwpsrec`）。
> `tests/` 与 `tools/` 例外——测试文件靠 `test` 前缀被 gtest 发现，工具入口固定是 `main.cpp`。
> `src/` 下**不设例外**：CLI 的入口文件因此叫 `wpsrecmain.cpp`，exe 名字由 `OUTPUT_NAME` 决定。

## 0. 文档索引

| 文档 | 内容 |
| --- | --- |
| `docs/01-需求分析.md` | 按课程作业原文整理的可测需求（B1–B6、CLI 契约、进阶选做）、验收用例、里程碑 |
| `docs/02-设计思路.md` | 选型对比、架构分层、线程与同步、10 条关键决策（D1–D10）、打包与目录迁移 |
| `docs/03-接口与模块设计.md` | 端口与值类型的细化设计、依赖规则、命名与注释规范 |
| `docs/04-采集模块实现.md` | 采集模块的分层与契约、为什么不用 Qt 抓屏、测试策略、真实抓屏实测数据 |
| `docs/05-封装模块实现.md` | 封装模块的状态机与错误码、movflags 与时间基的坑、空轨道行为、回读测试策略 |
| `docs/06-编码模块实现.md` | 编码模块的后端探测（为什么不能写死 libx264）、时间基与 B 帧取舍、flush 语义、真码流回读、**已知风险 C1/C2**、第二轮修订 M1–M6；音频侧（AAC）：后端顺序、攒帧与时间戳（§7） |
| `docs/07-会话模块实现.md` | 装配顺序与理由、**停止序列（encode→flush→close→finalize→发布产物）**、暂停为什么不 flush、失败即放弃（`.part` 例外保留）、**唯一写盘线程**、音画同零点（音频作主时钟）、**`.part` 收尾与强杀恢复（AC-22）** |
| `docs/08-代码评审记录.md` | 全链路多轮评审：问题清单、子代理核实结论、修复与变异验证 |

交付形态：GUI `wpsrecorder.exe` + CLI `wpsrecorder_cli.exe`，两者共用 `include/wpsrec/` 这一套接口。

## 1. 命名与注释规范

| 对象 | 规则 | 例子 |
| --- | --- | --- |
| 文件名 | 全小写连写，**且以 `wpsrec` 开头**（接口文件为 `iwpsrec`） | `wpsrecvideoframe.h`、`wpsrecframepacer.cpp`、`iwpsrecencoder.h` |
| 接口文件名 | 保留 `i` 前缀 + 保留 `WpsRec` 前缀名 | `iwpsrecencoder.h` 对应 `IWpsRecEncoder` |
| 类型名 | `WpsRec` 前缀 + 驼峰 | `WpsRecVideoFrame`、`WpsRecRecordingConfig` |
| 接口名 | `IWpsRec` 前缀 + 驼峰 | `IWpsRecVideoEncoder`、`IWpsRecRecordingSession` |
| 函数名 | 首字母小写驼峰（成员函数、自由函数一致） | `isOpen()`、`writeHeader()`、`onVideoFrame()` |
| 成员变量 | `m_` 前缀 + 驼峰 | `m_code`、`m_planeCount` |
| 静态成员 | `s_` 前缀 + 驼峰 | `s_defaultTimebase` |
| 全局变量 / 常量 | `g_` 前缀 + 驼峰 | `g_maxVideoPlanes`、`g_millisecondTimebase` |
| 枚举值 | 首字母大写驼峰（PascalCase） | `WpsRecErrorCode::InvalidArgument`、`WpsRecPixelFormat::Yuv420p` |

**代码里不出现自定义的全小写 + 下划线标识符**（`std::` 等第三方名字不受此约束）。
纯值对象的公开字段（`WpsRecVideoFormat::width`、`WpsRecRecordingConfig::video`）不加 `m_`：
它们是公开的数据名而不是类的内部状态，加了只会让聚合初始化和表达式变难读。

公共头里的每个类型、每个接口函数都按同一模板注释，读头文件即可判断"能不能调、什么时候调、失败会怎样"：

```cpp
/**
 * @brief 打开编码器并完成参数协商。
 * @param[in] format 期望的输入帧格式。
 * @param[in] config 码率 / 质量 / 调优档。
 * @return 成功返回 Ok；参数非法返回 InvalidArgument；重复打开返回 AlreadyExists。
 * @pre  isOpen() == false
 * @post 成功后 isOpen() == true 且 parameters() 自洽；失败时不改变对象状态。
 * @note 失败不会留下半开状态，调用方可换参数重试。
 */
virtual WpsRecStatus open(const media::WpsRecVideoFormat& format,
                          const WpsRecEncoderConfig& config) = 0;
```

`tests/unit/testnamingconvention.cpp` 把上表变成断言（共 13 条用例）：文件名带大写、文件名不带
`wpsrec` 前缀（`src/` 也一起扫）、出现裸名类型（例如直接写 `class VideoSource`）、出现 snake_case
标识符、类内部状态缺 `m_` 而值对象公开字段带了 `m_`、全局变量缺 `g_`、枚举值不是大写驼峰、
替身事件名不带 `kind:` 前缀 —— 任意一条不满足，测试立刻失败。

## 2. 环境要求

| 项 | 要求 |
| --- | --- |
| 编译器 | MSVC 19.3x（VS 2022）或 GCC 13+ / Clang 16+，需 C++20 |
| CMake | ≥ 3.20 |
| GoogleTest | 自备，或配置时加 `-DWPSREC_FETCH_GTEST=ON` 自动下载 |
| FFmpeg | 编/解封装与编码适配层需要**开发包**（`include/` + `lib/`，共享版另需 `bin/` 下的 DLL）。不开则相关模块整体跳过 |
| Qt6 | **只有 GUI 需要**（`-DWPSREC_BUILD_GUI=ON`，组件：Widgets）。不开则 `src/gui` 整个不进构建 |

## 3. 构建与测试

最短路径（Windows，自动加载 MSVC 环境）：

```bat
scripts\build.bat
```

手动：

```bat
cmake -S . -B build -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Debug ^
      -DWPSREC_BUILD_TESTS=ON -DWPSREC_FETCH_GTEST=ON
cmake --build build
cd build && ctest --output-on-failure
```

GitHub 访问不稳定时，先把 googletest 源码放到本地，再指向它：

```bat
cmake -S . -B build -G "NMake Makefiles" -DWPSREC_FETCH_GTEST=ON ^
      -DFETCHCONTENT_SOURCE_DIR_GOOGLETEST=D:/deps/googletest-1.15.2
```

带封装模块（FFmpeg 装在自己目录下时用 `WPSREC_FFMPEG_ROOT` 指过去）：

```bat
cmake -S . -B build -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Debug ^
      -DWPSREC_BUILD_TESTS=ON -DWPSREC_FETCH_GTEST=ON ^
      -DWPSREC_WITH_FFMPEG=ON -DWPSREC_FFMPEG_ROOT=E:/C++/Libraries/ffmpeg-shared
```

共享版会把 `avformat/avcodec/avutil/swresample/swscale` 五个 DLL 拷到测试程序旁边，
因此 `ctest` 不需要额外的 `PATH` 配置。

**GUI（`wpsrecorder.exe`）默认不构建**，要多带两个参数：

```bat
cmake -S . -B build -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Debug ^
      -DWPSREC_WITH_FFMPEG=ON -DWPSREC_FFMPEG_ROOT=E:/C++/Libraries/ffmpeg-shared ^
      -DWPSREC_BUILD_GUI=ON -DWPSREC_QT_ROOT=D:/Qt/6.7.2/msvc2019_64
cmake --build build --target wpsrecorder
```

产物在 `build/src/gui/wpsrecorder.exe`。构建后会自动做两件事：拷 FFmpeg 的五个 DLL；
找到 `windeployqt` 就把 Qt 运行库与 `platforms/qwindows.dll` 一起部署过去——双击即可运行，
不需要额外配 `PATH`。**找不到时配置阶段会打一条 `CMake Warning`**（不是报错，exe 照样编得出来），
因为那种 exe 双击只会弹"找不到 Qt6Widgets.dll"。换机器交付时对 Release 包重跑一次
`windeployqt` 即可。

只要接口、不跑测试：`-DWPSREC_BUILD_TESTS=OFF`。

## 4. 接口一览

| 模块 | 接口 | 职责 | 关键约束 |
| --- | --- | --- | --- |
| 采集（视频） | `port::IWpsRecVideoSource` | 抓屏并推帧给 `IWpsRecVideoFrameSink` | `start` 只能成功一次；`stop()` 返回后不得再回调 |
| 采集（音频） | `port::IWpsRecAudioSource` | 麦克风/回环采集推帧给 `IWpsRecAudioFrameSink` | 同上；交错 PCM |
| 数据出口 | `IWpsRecVideoFrameSink` / `IWpsRecAudioFrameSink` / `IWpsRecPacketSink` | 模块之间的唯一接缝 | 上游线程同步调用，不得阻塞；返回错误即刻停 |
| 编码（视频） | `port::IWpsRecVideoEncoder` | `WpsRecVideoFrame` → `WpsRecEncodedPacket` | 未 open 调用 encode 必须返回 `FailedPrecondition` |
| 编码（音频） | `port::IWpsRecAudioEncoder` | `WpsRecAudioFrame` → `WpsRecEncodedPacket` | 同上 |
| 封装 | `port::IWpsRecMuxer` | 多流写入容器 | `write_packet` 单线程、按 DTS 交错；`finalize` 必须调用；`abort()` 默认删半成品，`keepOnAbort` 可保留 |
| 重封装 | `port::IWpsRecRemuxer` | 换容器不解码：包数据原样搬 | 不重编码；目标已存在返回 `AlreadyExists`；失败只删本次自建的目标（调用方不得代为删除）；源文件不动 |
| 会话 | `port::IWpsRecRecordingSession` | GUI/CLI 唯一入口：start/pause/resume/stop + 状态与统计 | 严格状态机；**收尾只能走"停采集 → flush → close → finalize → 发布产物"**，flush 后不得再喂帧 |
| 后期 | `IWpsRecTranscoder` / `IWpsRecSegmentJoiner` | 转码、裁剪、拼接 | 可取消，进度 0..1 |
| 设备 | `IWpsRecDeviceEnumerator` | 枚举屏幕/音频设备 | GUI 下拉框只依赖它 |
| 依赖注入 | `IWpsRecSourceFactory` 等 | 让会话层不 include Qt/FFmpeg | 组合根注入，测试可换 Fake |
| 基础设施 | `IWpsRecClock` / `IWpsRecLogger` | 单调时钟、日志 | `IWpsRecClock` 是全工程唯一时间源 |

## 5. 五条设计铁律

1. **接口层零第三方依赖**：`include/wpsrec/` 里没有 `<Q...>`、`<libav...>`、`<windows.h>`。
   `testheaderhygiene.cpp` 会扫描 `#include` 行，谁污染谁红。
2. **公共头自包含**：CMake 为每个头生成一个只 `#include` 它的翻译单元（`wpsrec_header_check`），
   漏 include 会在编译期暴露，而不是在别人机器上炸。
3. **失败只有一种表达**：`WpsRecStatus{code, message}` / `WpsRecResult<T>`，不跨模块抛异常、不返回裸 bool。
4. **时间只有一把尺子**：内部统一 `WpsRecMediaTime = nanoseconds`，只在交给容器时 `toTicks()` 换算。
5. **帧是只读、自持有的**：发布后是 `shared_ptr<const WpsRecFrameBuffer>`，消费者不必拷贝、不必加锁。

第 6 条是"元规则"：**上面这些约束尽量都写成测试**（包含命名），否则它们只是文档里的愿望。

## 6. 契约测试

`tests/contract/videoencodercontract.cpp` 把"编码器该有什么行为"写成可执行断言
（未 open 拒绝、重复 open 报 AlreadyExists、帧格式不符拒绝、pts 单调、
**flush 结束编码会话且 `isDrained()` 可观测**、close 幂等 …）。

同一套断言现在跑 `WpsRecFakeVideoEncoder`，将来 libavcodec 软编、NVENC 硬编接进来时，
**换一个工厂就能复用**，不用重写测试——这也是"调用方不需要读实现"的底气。

## 7. CLI 用法

`wpsrecorder_cli.exe`（名字由需求固定，不得改）。产物路径写 stdout，日志与错误写 stderr。

```bat
wpsrecorder_cli.exe --version
wpsrecorder_cli.exe --record --duration 10 --output out.mp4 --res 1280x720 --fps 30
wpsrecorder_cli.exe --start --output bg.mp4     :: 起后台录制后立即返回
wpsrecorder_cli.exe --status                    :: 一行 JSON
wpsrecorder_cli.exe --stop                      :: 停下并落盘
wpsrecorder_cli.exe --recover --dir out         :: 给残留 .part 收尾（冲突时只报告）
wpsrecorder_cli.exe --recover --dir out --rename   :: 冲突时收尾成 <名>.<时间戳>.mp4
wpsrecorder_cli.exe --recover --dir out --overwrite :: 冲突时先把旧成品备份成 <名>.<时间戳>.bak.mp4
wpsrecorder_cli.exe --recover --dir out --discard   :: 冲突时删掉 .part
```

`--record` / `--start` 启动时也会扫一遍输出目录，但只收尾**没有同名成品**的 `.part`；
遇到冲突把两份文件都留着并提示用 `--recover` 处理。默认策略是 `--keep`，程序不替用户决定
删哪一份。收尾成功后源 `.part` 会被删掉；删不掉（被别的进程占着）时成品照常产出、源原样保留，日志写出原因。

| 退出码 | 含义 |
| --- | --- |
| 0 | 成功 |
| 1 | 未归类的失败（内部错误；`--start` 拿到的 worker 退出码不在下表内时也归到这里） |
| 2 | 参数错误（含 `--res` 非偶数、`--audio mix` 未实现） |
| 3 | 设备不可用 / 被占用 |
| 4 | 输出失败（不支持该容器、编码或写盘失败） |
| 5 | 状态冲突（已有录制在进行、无录制时 `--stop`、或 `--recover` 遇到未处理的冲突） |
| 130 | 被 Ctrl+C 打断（已落盘） |

`--record` 运行期间 `--status` 报 `"state":"recording"`，但时长/帧数读不到（前台录制没有控制
管道，那两项是录制进程内部的账），内存与 CPU 仍从进程本身取真值，stderr 会说明是降级读数。
GUI 录制期间读到的也是这一份记录，同样是降级读数。
此时 `--start` 报 5（已有录制），`--stop` 报 5 并提示怎么停（`--record` 按 Ctrl+C，GUI 点“停止”）。
`--start` 等满 15 秒仍拿不到 worker 应答时：进程已退出就透传它的退出码，还活着就终止它再清
状态文件——不会留下一个谁也停不掉的后台进程。

`--status` 输出示例（必备字段之外追加 `paused` / `dropped_frames` / `output`）：

```json
{"state":"recording","duration_sec":12,"frames_written":360,"avg_fps":30.0,"mem_mb":512,"cpu_pct":18,"paused":false,"dropped_frames":0,"output":"out.mp4"}
```

已知限制（1080p 下帧率达不到 30 的原因与实测数据）见 `docs/02` §8.7；
`--recover` 的六个计数见同文档 §8.4。

## 8. GUI 用法

`wpsrecorder.exe`（需求 B4 的最小集，见 `docs/02` §7）。

1. 选保存目录（默认 `<视频库>/wpsrecorder`）；
2. 点「开始录制」——先显示"正在准备…"（开设备与协商编码器在这段时间里同步跑），随后状态灯变红、计时开始、状态条显示帧数/丢帧/体积/帧率；
3. 点「停止」——按钮立刻变成"正在收尾"，界面不卡（收尾在后台线程跑）；
4. 完成后窗口显示成品路径，「打开文件夹」直达所在目录。

参数面板的取值会自动保存：点「开始录制」时存一次，关窗时再存一次。配置文件在
`%LOCALAPPDATA%\wpsrec\wpsrecorder\settings.ini`（标准 INI，可手改）。重启后目标显示器、区域、
帧率、画质/码率、音源与增益、光标开关、倒计时、容器、文件名模板、保存目录都会回填；手改坏的
值（下拉框里没有的选项、越界数字、空目录）在读入时被规整回默认值，不会让界面留空白栏。
启动时扫描残留 `.part` 用的也是这份配置里的目录，不是固定的默认目录。

存不下时不会装作没事：点「开始录制」那次写失败会在提示行写"参数未能保存：…"，关窗那次写失败会
弹框——提示行会随窗口一起消失，只写提示行就等于没写。落点是在真机上跑出来的（启动一次、关窗，
文件出现在上面那个路径），不是从文档推的。

录制中关窗会先问一句，确认后同步收尾再退出；直接关资源管理器里的窗口不会被吞掉。

与 CLI 的关系（`docs/02` §8.6）：

| 场景 | 行为 |
| --- | --- |
| GUI 正在录，`wpsrecorder_cli --status` | 读到同一条 `session.json`，报 `recording` + 内存/CPU；帧数与时长是降级读数（0） |
| GUI 正在录，`--start` / `--record` / `--recover` | 退出码 5（录制锁在 GUI 手里），不抢占 |
| **GUI 空闲**（窗口开着但没录），CLI 的 `--record` / `--start` / `--recover` | 都能跑。GUI 只在录制期间持有 `Local\wpsrecorder.session`，空闲时不占锁 |
| CLI 正在录，打开 GUI | 窗口能打开（窗口锁是另一把 `Local\wpsrecorder.gui`）；点「开始录制」会提示"已有录制在进行" |
| 再开一个 `wpsrecorder.exe` | 提示"已经打开了"，退出码 0 |
| 上次被强杀留下 `.part` | 启动时先拿录制锁、再收尾无冲突的那部分并弹窗报告；锁被占就跳过（正在写的不是残骸）。冲突项两份都留，提示用 `--recover` 处理 |

GUI 的能力边界（都是**内核没有对应能力**，不是界面偷懒）：

| 项 | 现状 | 为什么 |
| --- | --- | --- |
| 窗口采集 | 只能选显示器与区域 | `WpsRecVideoTrackConfig` 只有 `deviceId`（显示器），采集层没有 HWND 路径 |
| 分辨率缩放 | 只显示"原生 W×H"，不给下拉 | 采集端按原始像素抓屏，不做缩放；要小尺寸只能用区域框选 |
| 点击高亮 | 参数面板里没有这一项 | 采集层没有"画点击光圈"的参数与绘制代码 |
| `mix` 音源 | 只给"不录声音/麦克风/系统声音" | 会话层对 `mix` 明确回 NotSupported |
| 剪辑页 | 未做 | `IWpsRecTranscoder` 与 `IWpsRecSegmentJoiner` 只有接口，`src/` 下没有任何实现，`WpsRecRuntime` 里也没有后期处理工厂 |

播放器页用 Qt Multimedia（`QMediaPlayer` + `QVideoWidget`）；`WPSREC_BUILD_GUI=ON` 时
`find_package` 会一并要求 `Multimedia` / `MultimediaWidgets`，缺了会当场报错而不是等点"播放"才失败。

## 9. 已知环境坑（本机实测）

| 现象 | 原因 | 处理 |
| --- | --- | --- |
| MinGW 链接报 `__imp__Exit` / `__imp_quick_exit` | 该 MinGW 发行版缺 UCRT 导入库，`std::_Exit` 无法链接（与本工程无关） | 用 MSVC 构建 |
| `find_package(GTest)` 成功但链接一堆 undefined | 找到的是 Miniconda 里 MSVC 版的 `gtest.lib`，MinGW 链不了 | 用 `-DWPSREC_FETCH_GTEST=ON`；CMake 也会提前拦截并报错 |
| MSVC 报大量 C4430/C2059 语法错 | 源文件按 GBK 代码页解析，中文注释里的字节被当成续行符 | 已在 `wpsrec_api` 上挂 `/utf-8` |
| `vcvars64.bat` 后 `WindowsSdkDir` 为空，链接期报找不到 `rc.exe` | 环境无法读注册表（`reg.exe` 被安全策略拦截）来定位 SDK | 手动补 `INCLUDE` / `LIB` / `PATH`，或在正常桌面环境下重开终端 |
