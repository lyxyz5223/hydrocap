# wpsrec — 录屏工具的接口层、采集实现与测试

C++20 / CMake 工程。当前进度：**接口层 + 屏幕采集（GDI 视频）+ WASAPI 音频采集（回环/麦克风）
+ 音频设备枚举（麦克风与系统回放端点，含友好名、默认标记、原生格式）+ 容器封装（libavformat）
+ 重封装（remux 流拷贝）+ 视频/AAC 编码（libavcodec）+ 会话编排（音画同文件，能 start/stop
出可播文件，音频作主时钟把两路首包对齐，录制写 `<目标名>.part` 并在停止时换封装成目标容器，
强杀后已写内容仍可播）+ CLI 入口（九个子命令、退出码、单行 JSON、后台录制的 worker + 命名管道 +
`session.json`、启动时给无冲突的残留 `.part` 收尾、`--recover` 按策略处理冲突）+ GUI 入口
（`wpsrecorder.exe`：简洁/高级两种主界面、设置窗口、参数面板、采集源预览、录制模式（整屏/区域/窗口）+
「选择」按钮、
录制分辨率（缩放输出）、录制区域上的大号倒计时浮层（窗口模式用进程外 `SetWinEventHook` 监听目标窗口的移动/缩放并跟随，整屏/区域开始时定位一次，主窗口最小化也不消失；倒计时开始前先把设备、编码器、封装器准备好，倒计时结束只剩启动采集源，工具栏出现时计时从 `00:00:00` 开始；浮层是圆形卡片，数字在上、说明在下，带淡入与每秒脉冲、半透明底和投影，背景色可在设置里改）、开始（录制中变为停止）/暂停/继续、录制计时、录制历史（播放器左侧，
双击回放，播放时列表不关闭）、截图、图标化按钮（SVG，iconoir 风格）、状态提示、停止后定位文件与播放器页（播放/暂停、拖动、
音量与静音、0.5×–2× 倍速、全屏，空格/F11/Esc 与画面双击都能操作）；开始录制时可选"最小化到任务栏 /
隐藏到托盘 / 不最小化（用 WDA 排除出捕获）"；参数落盘、重启回填；窗口单实例、启动时收尾残留 `.part`、
录制期间写 `session.json` 供 `--status` 读取；录制锁只在使用期间持有，空闲时 CLI 照常可用；悬浮条与倒计时都是
没有 Qt 父窗口、也没有 Win32 owner 的顶层窗口，最小化/隐藏主窗口时不会跟着消失；悬浮条显示在录制区域水平居中的上方，
并用 `WDA_EXCLUDEFROMCAPTURE` 排除出捕获；窗口录制优先走 Windows Graphics Capture 抓**客户区**（不含标题栏/边框/主题色边），
WGC 不可用时才回落 `PrintWindow`；全屏录制按 WGC → DXGI → GDI 自动降级（`--backend` 可强制），
窗口缩放时把内容等比缩到固定帧，被遮挡也能录；开始菜单/游戏全屏/最小化导致 DDA 短暂失效时保留上一帧并自动重建，
不中断录制；点击高亮按
`WH_MOUSE_LL` 记点击、逐帧合成光圈（主色环 + 一道同形偏移的衬托色阴影，主色与背景撞色时靠阴影拉开
对比，两道颜色与半径、时长都可调））已落地**。
`ctest` 670 条全绿，其中 GUI 224 条在 `tests/gui`（主窗口 45、设置窗口 6、参数映射 30、参数持久化 20、播放器/剪辑页 36、控制器 12、坐标换算 8、浮层与窗口点选等，共 27 个套件），采集层新增窗口录制 13、WGC 抓屏 13、点击高亮 13、鼠标钩子 6（见 `docs/02` §9.1）。
整屏 60 fps 录制时，裁剪、缩放与 BGRA→NV12 都在 GPU 上完成（WGC 走 `ID3D11VideoProcessor`），CPU 只付读回一帧 NV12 的代价：1080p 实测整机 CPU 约 1.5%（18 核），与 OBS 同一量级；开点击光圈时 GPU 只缩放、仍交 BGRA（圆圈按 BGRA 逐像素混合），缩放比例由 `draw()` 换算。
剪辑：GUI 播放器页（录制结束后自动打开）带一个可收起的编辑面板，分**裁剪 / 拆分 / 合并**三页——
裁剪是入点/出点微调框 + "取当前播放位置" + "导出片段"，产物 `<原名>_trim.<原扩展名>`；
拆分是切点列表（按时间自动升序，可增删清空）导出到 `<原名>_parts/<原名>_partN.<原扩展名>`；
合并是按清单顺序拼接（可增删、上下移），默认输出 `<第一段主名>_joined.<原扩展名>`。
三条链路都在线程里跑、100 ms 轮询进度且可取消，目标已存在一律拒绝；能流拷贝就流拷贝，
入点不在关键帧上由后端自动降级重编码。
CLI 另有 `--trim`（裁剪首尾）、`--split`（按时间点拆分）、`--join`（多段合并），转码器与分段
拼接器都在 `src/mux`（`WpsRecLibavTranscoder` / `WpsRecLibavSegmentJoiner`），与 GUI 是同一套后端。
分发：`scripts\package.ps1` 一条命令产出免安装 zip 与 NSIS 安装包，见本文 §10。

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
│  │  ├─ wpsreclicommands.*         九个子命令的实现与前置检查（录制 6 + 剪辑 3）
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
│  ├─ cli/                     CLI 测试：testcliparser（46，含时间码三种写法与剪辑三子命令）、
│  │                           testclistatusjson（9）、
│  │                           testclirecovery（11，假封装器工厂；"源删不掉"那条用
│  │                           tools/file_lock 起一个独立进程占住文件）、
│  │                           testclisessionfile（8，前台记录/损坏文件/pid 溢出/INT64_MIN 边界）、
│  │                           testclipipe（7，一问一答、超时后仍可用、客户端半路消失后实例复位、
│  │                           服务端接了不回时按预算返回）、
│  │                           testcliworker（5，cmd 字段分派、嵌套 cmd 不误判、主循环退出条件）
│  ├─ contract/                videoencodercontract / muxercontract（可复用契约）
│  └─ fake/                    fakeclock / fakesources / fakeencoders / fakemuxer /
│                              fakesinks / fakesession / fakeeventlog（三线程共用的事件日志）
├─ scripts/build.bat           一键配置 + 构建 + 跑测试
├─ scripts/package.ps1         打包：Release 构建 → 组装 → zip → NSIS 安装包 → 双验证
├─ scripts/wpsrecorder.nsi     NSIS 脚本（按用户安装、不弹 UAC、带版本资源）
├─ scripts/make_assets.py      生成程序图标与安装包竖幅位图（Pillow）
├─ assets/                     程序图标（入库，是构建输入）
│  ├─ wpsrecappicon.ico        编进 exe：标题栏 / 任务栏 / Alt-Tab / 资源管理器
│  ├─ wpsrecappicon.png        编进 wpsrec_gui 的 qrc：Qt 的窗口图标
│  └─ wpsrecappicon.rc         上面那个 .ico 的资源描述（`IDI_ICON1 ICON`）
└─ pack/                       分发包产物目录（见 §10）
   ├─ work/                    唯一的中间物目录：build/ stage/ assets/ verify/
   └─ *.zip / *.exe / *.log    产物（都在 .gitignore 里）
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
| `docs/06-编码模块实现.md` | 编码模块的后端探测（为什么不能写死 libx264）、时间基与 B 帧取舍、flush 语义、真码流回读、**已知风险 C1（C2 已修）**、第二轮修订 M1–M6、**第三轮修订 §11：60fps 满帧（分带并行转换 + 探测帧缺 pts 把 `h264_mf` 误判为不可用）**；音频侧（AAC）：后端顺序、攒帧与时间戳（§7） |
| `docs/07-会话模块实现.md` | 装配顺序与理由、**停止序列（encode→flush→close→finalize→发布产物）**、暂停为什么不 flush、失败即放弃（`.part` 例外保留）、**唯一写盘线程**、音画同零点（音频作主时钟）、**`.part` 收尾与强杀恢复（AC-22）** |
| `docs/08-代码评审记录.md` | 全链路多轮评审：问题清单、子代理核实结论、修复与变异验证 |

`docs/CMakeLists.txt` 把这些 Markdown 挂进构建树：`cmake --build build --target wpsrec_docs`
会把它们原样复制到 `build/docs/`（**不进 `ALL`**，文档不是构建产物）。交付物要求 `docs/` 是仓库
的一部分，评审与打包从构建树取的时候就不用回源码目录翻了。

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
| FFmpeg | **完整构建必需**：编/解封装与编码适配层要开发包（`include/` + `lib/`，共享版另需 `bin/` 下的 DLL）。`scripts/build.bat` 默认打开并校验路径 |
| Qt6 | **完整构建必需**（GUI）。组件：Widgets、Multimedia、MultimediaWidgets、Svg（图标渲染）。只要内核与测试时用 `scripts\build.bat --no-gui` |

## 3. 构建与测试

默认是**完整构建**：FFmpeg 编解码/封装层、CLI、Qt GUI、全部测试。缺依赖直接报错，
不静默降级——少了 FFmpeg，编出来的录制器根本不能编码。

最短路径（Windows，脚本自己加载 MSVC 环境）：

```bat
scripts\build.bat
```

Release 构建，或只要内核与测试（没装 Qt 的机器）：

```bat
scripts\build.bat Release
scripts\build.bat Debug --no-gui
```

生成器固定 **Ninja**：NMake 会静默忽略 `--parallel`（本工程全量 435 秒 vs Ninja 88 秒，
增量 13 秒）。

中文版 MSVC 的 `/showIncludes` 输出是「注意: 包含文件:」，如果构建系统没有识别这个前缀，
改了头文件 `.obj` 也不会重编，最后链接出布局不一致的 exe（典型症状是关窗时
`Run-Time Check Failure #2 - Stack around the variable 'window' was corrupted`）。
CMake 3.30 会先尝试自行检测；检测不到时，`CMakeLists.txt` 用当前 `cl.exe` 编译一个只含
`<stdio.h>` 的探针，从真实输出里取前缀，不写死语言。若探针也失败，再用 `VSLANG=1033`
强制英文重试，并且只有确实拿到英文前缀 `Note: including file:` 才采用，同时用编译器
launcher 让实际编译也输出英文；两次都失败（包括系统没装英文语言资源、`VSLANG` 被忽略）
会给出警告，头文件依赖可能失效。这时可从 vcvars 重新配置，或用
`-DCMAKE_CL_SHOWINCLUDES_PREFIX=...` 显式指定。从旧构建目录升级、或仍遇到这类 ABI 崩溃时，
删掉 `build` 重新配置/全量构建一次即可。

**依赖路径一条都不写死**，每个根目录按顺序取：命令行参数 `--ffmpeg <dir>` / `--qt <dir>` →
环境变量 `WPSREC_FFMPEG_ROOT` / `WPSREC_QT_ROOT` → 项目内 `third_party\ffmpeg` /
`third_party\Qt6`。三者都没有时报错退出并列出这三种方式，不会退回某个作者机器上的路径。
装在别处时就靠参数或环境变量：

```bat
scripts\build.bat --ffmpeg <FFmpeg 开发包根目录> --qt <Qt6 根目录>
set WPSREC_FFMPEG_ROOT=<FFmpeg 开发包根目录>
set WPSREC_QT_ROOT=<Qt6 根目录>
```

与脚本等价的手动命令（`%...%` 是上面那两个环境变量）：

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug ^
      -DWPSREC_BUILD_TESTS=ON -DWPSREC_FETCH_GTEST=ON ^
      -DWPSREC_WITH_FFMPEG=ON -DWPSREC_FFMPEG_ROOT="%WPSREC_FFMPEG_ROOT%" ^
      -DWPSREC_BUILD_GUI=ON -DWPSREC_QT_ROOT="%WPSREC_QT_ROOT%"
cmake --build build --parallel
cd build && ctest --output-on-failure
```

**测试必须串行跑**（就是上面这条，不要加 `-j`）：`tests/gui` 的主窗口那 45 条用同一个
`QApplication` 加可编排的假会话工厂，并行时进程间抢 Qt 的平台插件与临时配置目录，会出现随机失败
（症状是控件还没建好就断言，或事件没投递到）。串行约 100 s，代价可以接受；失败一次重跑排查的
时间远不止这些。

`third_party/googletest-1.15.2/` 是约定的本地副本位置（已在 `.gitignore` 里，不入库）。
它存在时 `scripts/build.bat` 会自动带上 `-DFETCHCONTENT_SOURCE_DIR_GOOGLETEST`，不再访问
GitHub；本机走代理访问 github.com 是 502，所以这一步是必需的。手工配置时同理：

```bat
cmake -S . -B build -G Ninja -DWPSREC_FETCH_GTEST=ON ^
      -DFETCHCONTENT_SOURCE_DIR_GOOGLETEST=third_party/googletest-1.15.2
```

取源码（镜像可用时）：

```bat
git clone --depth 1 --branch v1.15.2 https://gitee.com/mirrors/googletest.git third_party/googletest-1.15.2
```

共享版 FFmpeg 会把 `avformat/avcodec/avutil/swresample/swscale` 五个 DLL 拷到测试程序旁边，
因此 `ctest` 不需要额外的 `PATH` 配置。

**CMake 选项本身**仍是保守默认：`WPSREC_WITH_FFMPEG` 与 `WPSREC_BUILD_GUI` 都默认 `OFF`
（`cmake/wpsrecoptions.cmake`），只有走 `scripts/build.bat` 才是完整构建。手工配置时若漏了
这两个开关，得到的是不含编码/封装模块的版本，录制会直接失败。

**GUI（`wpsrecorder.exe`）** 在 `scripts/build.bat` 里默认就编。只想单独重建这个 exe 时：

```bat
cmake --build build --target wpsrecorder --parallel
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
wpsrecorder_cli.exe --record --duration 10 --output out.mp4 --res 1280x720 --fps 30 --encoder auto
wpsrecorder_cli.exe --start --output bg.mp4     :: 起后台录制后立即返回
wpsrecorder_cli.exe --status                    :: 一行 JSON
wpsrecorder_cli.exe --stop                      :: 停下并落盘
wpsrecorder_cli.exe --recover --dir out         :: 给残留 .part 收尾（冲突时只报告）
wpsrecorder_cli.exe --recover --dir out --rename   :: 冲突时收尾成 <名>.<时间戳>.mp4
wpsrecorder_cli.exe --recover --dir out --overwrite :: 冲突时先把旧成品备份成 <名>.<时间戳>.bak.mp4
wpsrecorder_cli.exe --recover --dir out --discard   :: 冲突时删掉 .part
wpsrecorder_cli.exe --trim --input a.mp4 --begin 1:30 --end 2:00 --output b.mp4
wpsrecorder_cli.exe --split --input a.mp4 --at 2:00 --at 4:00 --out-dir parts
wpsrecorder_cli.exe --join --input parts/a_part1.mp4 --input parts/a_part2.mp4 --output c.mp4
```

### 剪辑（`--trim` / `--split` / `--join`）

时间写法三种都认：纯秒 `90`、`1:30`、`0:01:30.500`（毫秒精度，跟屏幕上看到的时间码一致）。

- `--trim`：`--input` 恰好一个、`--output` 一个。`--begin` 缺省从 0 开始，`--end` 缺省到结尾
  （`--end` 写成 0 也是"到结尾"，不是零长片段）。`--end` 早于等于 `--begin` 直接在解析期报错。
- `--split`：`--input` 一个、`--out-dir` 一个、`--at` 至少一个。刀口是"切在哪里"而不是"每段多长"：
  `--at 2:00 --at 4:00` 得到 `[0,2:00) [2:00,4:00) [4:00,结尾)` 三段，落在 `<out-dir>` 下，
  文件名为 `<原名>_part1.mp4`、`_part2` …。刀口顺序不影响结果（内部排序），重复或 0 位置会被拒。
- `--join`：`--input` 至少两个、`--output` 一个。**顺序就是拼接顺序**。拼接只做流拷贝：参数
  （流数、编码、分辨率、采样率、声道数）不一致会报错而不是偷偷重编码——悄悄换一种算法会让
  "为什么变慢了、画质为什么变了"藏进用户没要求的操作里。容器由 `--output` 扩展名决定。

三条命令都不拿录制锁：它们只读已有文件、写新文件，录制进行中也能剪。产物已存在时**不覆盖**
（退出码 5），要先自己移走或改名——转码器与拼接器都是这个约定，CLI 不额外加开关替用户决定。
`--split` 中途失败时，已切出的段会保留（它们各自都是完整可播文件）。

`--encoder auto|software|hardware`（默认 `auto`）：`auto` 按目标负载选——30fps 软件优先
（开始快），60fps 硬件优先（每帧预算更紧）。`software` / `hardware` 是显式选择：这一类里
一个可用后端都没有时报错（错误里带 `preference=`），**不会静默换到另一类**。

`--record` / `--start` 启动时也会扫一遍输出目录，但只收尾**没有同名成品**的 `.part`；
遇到冲突把两份文件都留着并提示用 `--recover` 处理。默认策略是 `--keep`，程序不替用户决定
删哪一份。收尾成功后源 `.part` 会被删掉；删不掉（被别的进程占着）时成品照常产出、源原样保留，日志写出原因。

| 退出码 | 含义 |
| --- | --- |
| 0 | 成功 |
| 1 | 未归类的失败（内部错误；`--start` 拿到的 worker 退出码不在下表内时也归到这里） |
| 2 | 参数错误（含 `--res` 非偶数、`--audio` 取值不在 `none/mic/system/mix` 之内） |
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
2. 点「开始录制」——倒计时开始前先显示"正在准备…"（开设备、协商编码器、建封装器在这段时间里同步跑；没有倒计时就在开始前做），随后才进入倒计时；倒计时结束只剩启动采集源，通常几十毫秒进入录制。状态灯变红、计时从 `00:00:00` 开始、状态条显示帧数/丢帧/体积/帧率；
3. 点「停止」——按钮立刻变成"正在收尾"，界面不卡（收尾在后台线程跑）；
4. 完成后高级模式显示成品路径；「打开文件夹」两种模式都可用（简洁模式为图标，没有成品也能先打开保存目录）。

主界面默认是**简洁模式**：窗口本身是一个小工具（480×360），顶栏只有标题和两个图标（切高级/设置）；
「录制设置」里只放录制模式（整屏/区域/窗口）、分辨率、倒计时、视频格式；底部是开始（录制中变成停止）/暂停、
截图、录制历史和状态/计时。预览、成品路径、刷新目标和菜单栏都不显示；「打开文件夹」保留为右侧的图标按钮，
「录制历史」始终可见。暂停按钮只在录制/暂停时出现。
「录制模式」下拉只改状态，**不会主动弹选择器**；点「选择」才按当前模式去框区域或选窗口，整屏模式下该
按钮禁用。窗口模式会打开一个窗口列表，列表里的「点击选择…」进入全屏点选：鼠标移到哪个窗口，就用黄色
虚线框出它并显示标题和大小，单击选中，Esc/右键取消；列表和点选都保留。窗口列表里可勾选
「隐藏本程序窗口」，勾选后立即隐藏主窗口（列表和点选都生效），方便选到它后面的窗口。区域/窗口模式还没选就点开始
会被提示先选择，不会偷偷按整屏录。点右上「高级模式」
才展开帧率、画质/码率、音源、光标、抓取/编码方式、点击高亮、输出模板等参数，并显示预览和菜单栏。
「队列内存上限」默认 0（不限制），只按帧数最多保留 12 帧；填了 MB 数后按字节丢最旧帧，
4K 录制可据此把采集队列压在指定范围内，代价是编码变慢时可能多丢帧。
音源有四档：不录声音 / 麦克风 / 系统声音 / **麦克风 + 系统声音**。最后一档两路同时采、在会话里相加成
**一条**音轨（不是两条，MP4 双音轨兼容性差），混音后固定 48 kHz 立体声，两路共用面板上的那个增益滑条；
选了混音才会多出「系统声设备」一行，用来指定第二路的回放端点（默认设备留空即可），第一路固定是麦克风。
高级模式是"左侧大预览 + 右侧可滚动设置"；预览随窗口/预览框尺寸重绘，切目标或改分辨率时自动刷新。
「设置」打开独立的三页窗口（录制 / 音视频 / 输出），两处改的是同一份配置。倒计时除了状态条，
还会在**要录的区域中央**浮一个大号秒数（鼠标穿透、不会录进成片；只有窗口模式用进程外 `SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE)` 监听目标窗口，拖动/缩放事件一到就重算位置，整屏/区域在开始时定位一次，主窗口最小化时也不消失）。
倒计时期间目标与参数会锁住，避免浮层位置和最终录到的区域对不上。悬浮条显示时按录制区域水平居中、放在区域内部上方。「录制历史」按钮打开播放器，
历史列表在视频左侧；双击列表项播放，列表不会关闭；播放/暂停、静音、全屏是图标按钮，全屏纯黑底、不留白边。开始录制时可选隐藏到托盘（默认）、最小化到任务栏，
或保持窗口但用 `WDA_EXCLUDEFROMCAPTURE` 排除出捕获。设置成隐藏/最小化时，**按下开始、进入倒计时之前**就先把
主窗口收走（不再等倒计时归零），取消倒计时会立刻把窗口放回来。

悬浮条上除了暂停/停止，还有「截图」和画笔图标：截图与主界面截图按钮走同一条抓帧路径，录制中也能用；画笔图标打开一块独立的全屏标注层和一条可拖动的绘制工具栏，支持画笔/高亮/矩形/箭头/橡皮、颜色与粗细调整、撤销/清空。标注层、绘制工具栏、录制悬浮条是三个独立窗口，层次固定为“录制工具 > 绘制工具 > 标注层”，因此绘制时录制控制始终可点；标注层被 `WDA_EXCLUDEFROMCAPTURE` 排除、不会录进“画中画里套画中画”，笔画由视频处理器烧进成片，所以窗口/区域录制都生效。画到一半关闭画笔再打开，已画的内容会保留；只有开始新一轮录制时才清空。

高级设置里新增「摄像头画中画」：选设备、四角位置、大小百分比、左右镜像。

悬浮条默认放在屏幕工作区内，会避开任务栏；任务栏自动隐藏时，从对应边预留其滑出高度。悬浮条可以拖动，但拖动位置会被限制在当前屏幕的工作区内，不能压到任务栏上。高级设置里另有默认关闭的实验选项「使用更高的窗口层级」：Windows 8 及以上会尝试未公开的 window band 接口，把悬浮条压到任务栏之上；系统版本不满足或接口调用失败时，选项显示为“系统不支持”或自动回落到工作区避让。

录制时还能把画中画摆到屏幕上看：勾上「录制时在屏幕上显示画中画」，录制开始后屏幕上会浮出一个
可拖动、可滚轮缩放的小窗口，它摆在哪、多大，录制进去的画中画就跟着变（拖动结果会被记住，下次
录制沿用）。窗口右键可开「鼠标穿透」——打开后它不接收鼠标、也不挡下面的操作，适合在这个位置上
继续点内容；穿透状态无法再从窗口上操作，回到高级设置的「画中画窗口鼠标穿透」取消即可。合成时按摄像头自身宽高比算框，
区域/窗口尺寸变化只会让框等比缩放，**不会把画面拉变形**。摄像头在准备阶段打不开时会停止本次录制并弹窗提示；
如果录制过程中设备掉线，则只提示，不打断正在进行的录制。

播放器顶部多了「字幕」：可以手编/导入/导出 SRT 并烧成硬字幕（`subtitles` 滤镜），可以用 whisper 模型把音轨
识别成 SRT，也可以把一段文字用系统语音合成后混进原声。这三项都在进程内通过 `libavfilter` 等动态库完成，
不再启动外部 `ffmpeg.exe` / `ffprobe.exe`；缺少滤镜或没提供 whisper 模型时会明确提示，不会产生半截文件。

参数面板的取值会自动保存：点「开始录制」时存一次，关窗时再存一次。配置文件在
`%LOCALAPPDATA%\wpsrec\wpsrecorder\settings.ini`（标准 INI，可手改）。重启后目标显示器、区域、
分辨率、帧率、画质/码率、队列内存上限、音源（含混音的两路设备）与增益、光标开关、倒计时、容器、文件名模板、保存目录、简洁/高级模式、
摄像头画中画（开关/设备/位置/大小/镜像）、悬浮条高窗口层级实验开关、开始时窗口去向都会回填；手改坏的值（下拉框里没有的选项、越界数字、空目录、奇数分辨率）在读入时被
规整回默认值，不会让界面留空白栏。
启动时扫描残留 `.part` 用的也是这份配置里的目录，不是固定的默认目录。

存不下时不会装作没事：点「开始录制」、在设置窗口点确定、关窗这三次写失败都会弹框；前两次还会同时
把原因留在提示行。只写提示行不够——用户可能正看着录制区域，或者提示行又被后续状态覆盖，看起来就像
程序没反应。落点是在真机上跑出来的（启动一次、关窗，文件出现在上面那个路径），不是从文档推的。

录制中关窗会先问一句，确认后同步收尾再退出；直接关资源管理器里的窗口不会被吞掉。

与 CLI 的关系（`docs/02` §8.6）：

| 场景 | 行为 |
| --- | --- |
| GUI 正在录，`wpsrecorder_cli --status` | 读到同一条 `session.json`，报 `recording` + 内存/CPU；帧数与时长是降级读数（0） |
| GUI 正在录，`--start` / `--record` / `--recover` | 退出码 5（录制锁在 GUI 手里），不抢占 |
| GUI 或 CLI 正在录，`--trim` / `--split` / `--join` | 照常能跑。剪辑不拿录制锁，只读已有文件、写新文件；正在写的那个 `.part` 别当输入就行 |
| **GUI 空闲**（窗口开着但没录），CLI 的 `--record` / `--start` / `--recover` | 都能跑。GUI 只在录制期间持有 `Local\wpsrecorder.session`，空闲时不占锁 |
| CLI 正在录，打开 GUI | 窗口能打开（窗口锁是另一把 `Local\wpsrecorder.gui`）；点「开始录制」会提示"已有录制在进行" |
| 再开一个 `wpsrecorder.exe` | 提示"已经打开了"，退出码 0 |
| 上次被强杀留下 `.part` | 启动时先拿录制锁、再收尾无冲突的那部分并弹窗报告；锁被占就跳过（正在写的不是残骸）。冲突项两份都留，提示用 `--recover` 处理 |

GUI 的能力边界（**只剩界面层没做，内核侧都已就绪**）：

| 项 | 现状 | 为什么 |
| --- | --- | --- |
| 剪辑操作 | 裁剪/拆分/合并都有 GUI 面板与 CLI（`--trim` / `--split` / `--join`） | 后端（`WpsRecLibavTranscoder` / `WpsRecLibavSegmentJoiner`）与 `WpsRecRuntime::postProcess` 共用一套；切点列表、合并清单、默认输出名、进度与取消的实现见 `docs/02` §7.3 |
| 打包分发 | 有免安装 zip 与 NSIS 安装包（`scripts\package.ps1`） | 见本文 §10 |

播放器页用 Qt Multimedia（`QMediaPlayer` + `QVideoWidget`）；图标用 Qt Svg 渲染随工程分发的
SVG。`WPSREC_BUILD_GUI=ON` 时 `find_package` 会一并要求 `Multimedia` / `MultimediaWidgets` /
`Svg`，缺了会当场报错而不是等点"播放"/渲染图标才失败。

## 9. 已知环境坑（本机实测）

| 现象 | 原因 | 处理 |
| --- | --- | --- |
| MinGW 链接报 `__imp__Exit` / `__imp_quick_exit` | 该 MinGW 发行版缺 UCRT 导入库，`std::_Exit` 无法链接（与本工程无关） | 用 MSVC 构建 |
| `find_package(GTest)` 成功但链接一堆 undefined | 找到的是 Miniconda 里 MSVC 版的 `gtest.lib`，MinGW 链不了 | 用 `-DWPSREC_FETCH_GTEST=ON`；CMake 也会提前拦截并报错 |
| MSVC 报大量 C4430/C2059 语法错 | 源文件按 GBK 代码页解析，中文注释里的字节被当成续行符 | 已在 `wpsrec_api` 上挂 `/utf-8` |
| `vcvars64.bat` 后 `WindowsSdkDir` 为空，链接期报找不到 `rc.exe` | 环境无法读注册表（`reg.exe` 被安全策略拦截）来定位 SDK | 手动补 `INCLUDE` / `LIB` / `PATH`，或在正常桌面环境下重开终端 |

## 10. 打包与分发

`pack\` 只放**产物**和**一个**中间物目录，脚本在 `scripts\`：

```
pack\
├─ work\                      唯一的中间物目录（可整删，删了重跑脚本会重建）
│   ├─ build\                 Release 构建树
│   ├─ stage\<包名>\          组装暂存：exe + Qt/FFmpeg/VC 运行库
│   ├─ assets\                安装包位图与图标（由 scripts\make_assets.py 生成）
│   └─ verify\{zip,smoke,install}\  验证目录
├─ wpsrecorder-<版本>-win64.zip          合包（默认，GUI + CLI）
├─ wpsrecorder-<版本>-setup.exe
├─ wpsrecorder-gui-<版本>-win64.zip      分包：仅 GUI
├─ wpsrecorder-gui-<版本>-setup.exe
├─ wpsrecorder-cli-<版本>-win64.zip      分包：仅 CLI
├─ wpsrecorder-cli-<版本>-setup.exe
├─ MANIFEST.txt
└─ package.log
scripts\
├─ package.ps1                一条命令跑完六步
├─ wpsrecorder.nsi            NSIS 安装包脚本
└─ make_assets.py             生成 welcome.bmp 与 wpsrecorder.ico（需要 Pillow）
```

默认等价于“合在一起、GUI 与 CLI 都打”：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\package.ps1
```

按需要选择布局与组件：

```powershell
# GUI 与 CLI 分开，各自一个 zip 与一个安装包
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\package.ps1 -Layout separate

# 只打 GUI（不需要 wpsrecorder_cli.exe；GUI 不依赖 CLI）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\package.ps1 -Components gui

# 只打 CLI
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\package.ps1 -Components cli
```

`-Layout` 取 `together`（默认）或 `separate`；`-Components` 取 `both`（默认）、`gui`、`cli`。只有 `-Layout separate -Components both` 才产出两套包；只选一个组件时布局参数不会拆出空包。

常用参数：`-Version 0.1.0`（不给时优先从 `wpsrecorder_cli.exe --version` 读，纯 GUI 包从 `CMakeLists.txt` 的 `project(VERSION)` 读）、
`-SkipBuild`（复用 `pack\work\build`）、`-Reconfigure`、`-QtRoot` / `-FfmpegRoot` / `-CMake` / `-VsPath` / `-NsisPath`（工具装在别处时指定）。

六个步骤：

| 步骤 | 做什么 | 为什么这么做 |
| --- | --- | --- |
| 0/6 工具链 | 定位 VS 2022 / CMake / Ninja / Qt / FFmpeg / NSIS；用 `Microsoft.VisualStudio.DevShell.dll` 进 VS 环境 | 不用 `call vcvars64.bat`（路径带空格，cmd 引号转义太脆）；缺哪个依赖就当场报错并给出补救建议 |
| 1/6 配置 | `pack\work\build`，`Release` + Ninja，`WPSREC_BUILD_TESTS=OFF`、`WPSREC_BUILD_TOOLS=OFF`、`WPSREC_BUILD_GUI=ON`、`WPSREC_WITH_FFMPEG=ON` | **必须另建一棵 Release 树**：原来的 `build\` 是 Debug，链接 `ucrtbased.dll` / `vcruntime140d.dll`，分发出去在别人机器上直接起不来；也不能用 `_b.bat Release` 就地重配，那会毁掉正在用的 Debug 测试树 |
| 2/6 构建 | 按 `-Components` 只点名需要的目标（`wpsrecorder` 和/或 `wpsrecorder_cli`） | 测试与探针工具不进分发包；只打 CLI 时不必编 GUI |
| 3/6 组装 | `pack\work\stage\<包名>`：需要的 exe + `windeployqt` 的 Qt 运行库与插件（仅 GUI 包）+ FFmpeg 五个 DLL（`avcodec-62` / `avformat-62` / `avutil-60` / `swscale-9` / `swresample-6`）+ 从 `%SystemRoot%\System32` 拷的 VC 运行库本体 + `README.txt` | `windeployqt --compiler-runtime` 给的是 `vc_redist.x64.exe` 安装器（要用户点下一步），换成运行库本体才叫"双击就能跑"；windeployqt 带进来的 `avcodec-60` 等 60/58 版 DLL 是 Qt Multimedia 自己要用的，不能删；CLI 包不需要 Qt |
| 4/6 免安装包 | 合包 `pack\wpsrecorder-<版本>-win64.zip`；分包 `wpsrecorder-gui-...` 与 `wpsrecorder-cli-...`，顶层目录名与包名一致 | 解压到桌面不会把几十个文件撒一地；zip 条目名用 `/` 分隔（手工建条目，`CreateFromDirectory` 在 .NET Framework 下会写反斜杠，别的系统上解出来是没有目录的一堆文件） |
| 5/6 安装包 | 包名对应的 `-setup.exe`（NSIS 3，`scripts\wpsrecorder.nsi`）；CLI 包用独立注册表键与安装目录，不建快捷方式 | 按用户安装，`RequestExecutionLevel user` → **不弹 UAC**；合包与 GUI 包可在"选择组件"页取消勾选快捷方式；CLI 包与 GUI 包可并存；注册表卸载项、"设置 > 应用"里能看到名称/版本/体积 |
| 6/6 验证 | 每个包分别验证：解压 → 有 CLI 的跑 `--version` 与真录 3 s；有 GUI 的启动后存活 5 s；再静默安装到独立目录 → 同样跑一遍 → 静默卸载 → 确认主程序已删 | 打包脚本自己报告"验证通过 / 失败的原因"，而不是打完就看运气 |

产物（本机实测，Release、52 个文件、191 MB 未压缩）：

| 文件 | 大小 | 说明 |
| --- | --- | --- |
| `pack\wpsrecorder-0.1.0-win64.zip` | 81.1 MB | 合包，解压即用，`wpsrecorder\` 顶层目录 |
| `pack\wpsrecorder-0.1.0-setup.exe` | 57.3 MB | 合包，solid LZMA，带版本资源；`setup /S /D=<目录>` 可静默安装 |
| `pack\wpsrecorder-gui-0.1.0-win64.zip` | 80.8 MB | 分包：仅 GUI |
| `pack\wpsrecorder-cli-0.1.0-win64.zip` | 42.6 MB | 分包：仅 CLI |
| `pack\wpsrecorder-cli-0.1.0-setup.exe` | 29.7 MB | 分包：仅 CLI，独立安装目录与卸载项 |
| `pack\MANIFEST.txt` | — | 构建配置、逐文件大小与 SHA256、验证结论 |
| `pack\package.log` | — | 每一步的耗时与输出 |

三个会咬人的细节：

1. **两个脚本必须是 UTF-8 with BOM**。`scripts\package.ps1` 被 Windows PowerShell 5.1 按系统代码页（本机 936）读，
   没有 BOM 中文注释会让解析器就地报 `Missing closing ')'`；`scripts\wpsrecorder.nsi` 没有 BOM 时 `makensis` 报
   `Bad text encoding`。很多编辑器和补丁工具会顺手把 BOM 去掉——打包脚本现在会在编译前自己补上 `.nsi` 的 BOM。
2. 静默安装的 `/D=` **必须是最后一个参数且不能带引号**，所以验证目录用 `pack\work\verify\install\<包名>`（没有空格）。
3. `pack\work\`、`*.zip`、`*.exe`、`*.log`、`MANIFEST.txt` 都在 `pack\.gitignore` 里；仓库只提交 `scripts\` 下的三个脚本与 `pack\.gitignore`。
   中间物全在 `pack\work\` 一个目录下（子目录随意加），删掉它不影响任何源码。

### 10.1 安装界面的两处硬骨头

安装包的外观不是"套个主题"就能好的，本机（150% 缩放）上实测卡过两次：

| 症状 | 根因 | 做法 |
| --- | --- | --- |
| 整张窗口发虚、边缘毛 | NSIS 3.08 默认不声明 DPI 感知，150% 缩放下整个窗口被位图拉伸 1.5 倍 | `ManifestDPIAware true` + `ManifestDPIAwareness PerMonitorV2`；界面按 `GetDpiForSystem()` 算字号，不再让系统拉伸 |
| 汉字之间被撑开半格，像"安 装 屏 幕 录 制" | 对话框模板字体是 `MS Shell Dlg`，中文上落到不含汉字字形的西文字体，GDI 逐字回退 | 覆盖 `LangString ^Font`（MUI 的页眉标题用它）+ 每页显示时给 `mui.WelcomePage` / `DirectoryPage` / `FinishPage` / `Header.SubText` 发 `WM_SETFONT`，字体换成 `Microsoft YaHei UI` |

配套细节：欢迎页只留"欢迎安装 wpsrecorder 0.1.0"+"点击「下一步」继续"，完成页只写"安装完成"与安装路径——不写功能介绍；
页眉横幅去掉了（它在 150% 下被压成 215×63，纵横比 2.63 → 3.4，圆点变椭圆、副标题贴边被切），空出来的位置由标题 + 副标题 +
右上角程序图标承担；目录框默认把光标放在路径末尾、左边滚出视野，每页显示时补一次 `EM_SETSEL 0 0` 让盘符露出来。

"要不要快捷方式"用的是 MUI 的**组件页**（`MUI_PAGE_COMPONENTS` + 两个普通 `Section`），不是自绘 `nsDialogs` 页面：
自绘那版控件确实建出来了、坐标也在可视区内（`EnumChildWindows` 能看到 `Button [798,528 450x18] 创建桌面快捷方式`），
但整页就是不重绘、只剩白底——不值得为它跟 NSIS 的绘制顺序较劲；组件页还自带"取消勾选 = 不装"的语义与原生控件。
组件页把右侧"组件描述"面板关掉（`MUI_COMPONENTSPAGE_NODESC`），否则那块只会显示一行提示语、把列表挤窄。

`pack\work\assets\` 里两张图由脚本生成，不要手改（缺了 `package.ps1` 会自动调它生成）：

```powershell
python scripts\make_assets.py   # 需要 Pillow；字体取 Windows 自带的 msyh.ttc / msyhbd.ttc
```

- `welcome.bmp`（328×628，即 164×314 的 2 倍）—— 欢迎页与完成页左侧的竖幅；2 倍是为了在 150% 缩放下仍然是原生像素，不糊。
- `wpsrecorder.ico`（16/24/32/48/64/128/256）—— 安装包窗口图标、快捷方式图标。

同一个脚本还会写 `assets\` 下的**程序图标**（这两份入库，不是中间物——它们是构建的输入）：

- `assets\wpsrecappicon.ico` —— 由 `assets\wpsrecappicon.rc` 以 `IDI_ICON1 ICON` 引用，`wpsrecorder.exe` 与
  `wpsrecorder_cli.exe` 都编进这个资源。管的是**文件图标**：资源管理器里那一枚、任务栏固定、Alt-Tab。
- `assets\wpsrecappicon.png` —— 编进 `wpsrec_gui` 的独立 qrc（前缀 `/appicon`），`wpsrec::gui::appIcon()`
  解码后交给 `QApplication::setWindowIcon()`，所有顶层窗口（主窗口、悬浮条、标注层、倒计时叠层、对话框）自动继承。

两者画的是同一个 `record_mark()`，视觉一致。为什么要分两份、而不是让 Qt 直接读 `.ico`：`.ico` 解码依赖
imageformats 插件（`qico.dll`），少部署一个插件就多一种"开发机上正常、干净机上图标是空"的故障；
PNG 在 QtGui 里是内建的。而 `.rc` 那一份也没法省——`setWindowIcon` 只管窗口，管不到 PE 里的文件图标。
