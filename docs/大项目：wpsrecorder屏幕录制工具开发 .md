# 屏幕录制工具开发 · 个人作业

## 一、作业说明

实现一个可用的**桌面屏幕录制工具**：把屏幕画面（和声音）录下来、保存成视频文件，并提供必要的录制控制与常用后期处理能力。

- **个人独立完成**，（技术栈要求 C++  &amp; Qt  &amp; ffmpeg ），目标平台Windows。

- 本作业只规定**要做什么、做到什么效果**；**模块怎么划分、用什么库、怎么设计架构，完全由你自己决定，AI时代好的架构思考比编码更重要**。

- 允许使用成熟的开源库（如 FFmpeg、Qt、SDL 等）作为底层能力；但**不得直接套用某个现成录屏软件的完整源码或"一键录屏"成品封装**，核心录制链路需由你打通并理解。

  

  功能参考：[wpsrecorder.zip](https://365.kdocs.cn/l/coQo1vdvMqHZ?kso_type=file&kso_extra=eyJ0eXBlIjoiZmlsZSIsImZpbGVfaWQiOiI1NzQwMDgzODI4MTUiLCJmaWxlX3NpemUiOjAsImZpbGVfdHlwZSI6InppcCIsImZpbGVfbGluayI6Imh0dHBzOi8vMzY1Lmtkb2NzLmNuL2wvY29RbzF2ZHZNcUhaIiwidmlld190eXBlIjoidGl0bGUiLCJvd25lciI6IjU3NDAwODM2MzU2MSJ9)

  

## 二、功能分层说明

功能分为两层，便于按自身进度取舍：

- **基础模块（必做）**：构成"能录、能存、能控"的最小可用录屏工具，需全部完成。

- **进阶模块（选做）**：在基础模块之上自由挑选。选做数量与难度体现能力深度；建议先保证基础模块的正确与稳定。

## 三、基础模块（必做）

### 3.1 EXE版本 （wpsrecorder.exe）

#### B1 屏幕录制

- 能录制**整个屏幕**的画面。

- 录制过程连续、无明显掉帧；屏幕上的变化（鼠标移动、窗口切换、内容滚动）能正确反映到录制结果中。

- 由用户明确控制开始/结束；连续录制至少 10 分钟不崩溃。

  ![图片](https://cloud-pic.wpsgo.com/d2RDcytUWnp1S3dtcU1RaG45VjNtV241MG5zUG5UMzlDYWtkYmw4SzVOYy9BQmFFdFFyampTUUl1RHhPZkd6QWxkWHhPSGZTS2JLZ1VDYVQzZGtVOGVzTUhIeHBpOFdxdzY3NGNYcjYrREpuSGlwTjdzTko1T3lxcFdkZ2I4aTFnMWd2ZUYvYXppSWNmM25zZnYwVUZ1cHljK2JsejVyY0dYYlJPcHJWc1l3NDMvQlBSZU05QzlyeDZTSUFHYWZUZm1LNUhpUWU0cjJPczVzT0hUeHdzb2NwUUhNZzAwOEdPaXVwT1ZaS3J0bTZFWVkvcnNOQnlmaFJGQzZndGcrRmlPY05kZlZ1K2xFQlJUa2hPU0ZGNGc9PQ==/attach/object/GVU5RFZKABQGC?&kso_type=image&kso_extra=eyJ0eXBlIjoiaW1hZ2UiLCJpZCI6IkdWVTVSRlpLQUJRR0MiLCJvd25lciI6IjU3NDAwODM2MzU2MSIsInJvdGF0ZSI6MCwic3RvcmFnZSI6ImJhc2UiLCJ3aWR0aCI6NzU3LCJoZWlnaHQiOjEwNDJ9)

  

#### B2 视频编码与文件输出

- 录制结果保存为**常见视频文件**（至少支持 MP4 / MOV/AVI/WAV/FLV等其他场景格式）。

- 视频参数可配置：分辨率、帧率、码率（或画质档位）。

- 文件正确落盘：录制结束后能正常播放，时长、画面、音画同步正确。

  ![图片](https://cloud-pic.wpsgo.com/d2RDcytUWnp1S3dtcU1RaG45VjNtV241MG5zUG5UMzlDYWtkYmw4SzVOYy9BQmFFdFFyampTUUl1RHhPZkd6QWxkWHhPSGZTS2JLZ1VDYVQzZGtVOGVzTUhIeHBpOFdxdzY3NGNYcjYrREpuSGlwTjdzTko1T3lxcFdkZ2I4aTFnMWd2ZUYvYXppSWNmM25zZnYwVUZ1cHljK2JsejVyY0dYYlJPcHJWc1l3NDMvQlBSZU05QzlyeDZTSUFHYWZUZm1LNUhpUWU0cjJPczVzT0hUeHdzb2NwUUhNZzAwOEdPaXVwT1ZaS3J0bTZFWVkvcnNOQnlmaFJGQzZndGcrRmlPY05kZlZ1K2xFQlJUa2hPU0ZGNGc9PQ==/attach/object/GXYCDGBKADQCI?&kso_type=image&kso_extra=eyJ0eXBlIjoiaW1hZ2UiLCJpZCI6IkdYWUNER0JLQURRQ0kiLCJvd25lciI6IjU3NDAwODM2MzU2MSIsInJvdGF0ZSI6MCwic3RvcmFnZSI6ImJhc2UiLCJ3aWR0aCI6NzYyLCJoZWlnaHQiOjEwMDV9)

#### B3 屏幕录制中音频录制

- 支持录制**麦克风**声音。

- 支持录制**系统正在播放的声音**（扬声器输出）。

- 支持**混合录制**（麦克风 + 系统声），并保证两路声音时间对齐。

- 最终音频和画面合在一起

  

#### B4 录制控制界面

- 提供图形界面，至少包含：**开始录制、停止录制、录制计时、录制状态提示**。

- 录制中界面能清晰反映"正在录制"状态；停止后能定位到刚生成的录制文件。

  

#### B5视频播放和剪辑

- **视频预览播放器**：内置播放器，能打开录制文件并支持播放/暂停、进度拖动、音量控制、倍速、全屏。

- **视频剪辑**：对录制文件裁剪首尾、按区间拆分、多段合并，并导出新文件。

  

#### **B6 其他功能**

-  **窗口录制**：选择某个窗口，只录制该窗口内容；窗口移动/缩放时录制范围跟随（或给出明确的处理策略）。

- **区域录制**：用鼠标框选屏幕上的任意矩形区域，只录制该区域。

- **暂停与继续**：录制过程中可暂停、可继续，暂停期间的画面不计入视频内容。

- **录制倒计时**：开始录制前显示 3/5 秒倒计时，倒计时结束才真正开始录制。

-  **鼠标光标与点击可视化**：录制画面中显示鼠标指针；可选地在鼠标点击处显示高亮圆圈（颜色、大小可调）。

-  **截图**：任意时刻截取当前屏幕（或当前录制画面），保存为图片文件。

- **设置项持久化**：将输出目录、分辨率、帧率、音源等设置保存到配置文件，重启后仍然生效

- **打包与分发**：把程序打包成可独立运行的安装包，在没有开发环境的机器上可直接安装使用。

  

### 3.2 命令行接口（CLI &amp; wpsrecorder\_cli.exe）

为保证评测脚本能自动驱动你的程序完成「启动、录制、停止、读状态」，你的程序**必须支持以下命令行接口**（子命令风格）。可执行文件放入 `bin/`，命令用法写入 `docs/`。

#### 3.2.1  通用参数（所有子命令可带）

- `--output <路径>`：录制输出文件路径（含 .mp4）。

- `--res <宽x高>`：分辨率，如 `1920x1080`，默认 1920x1080。

- `--fps <数值>`：帧率，默认 30。

- `--bitrate <数值>`：视频码率（kbps），默认按画质档位自动。

- `--audio <来源>`：音源，`none`（无）/ `mic`（麦克风）/ `system`（系统声）/ `mix`（混合），默认 `none`。

#### 3.2.2 子命令

|**子命令**|**作用**|**示例**|
|---|---|---|
|`--version`|输出程序版本号|`recorder --version`|
|`--record --duration <秒> --output <路径> ...`|录制指定时长后自动停止并落盘|`recorder --record --duration 30 --output out.mp4 --res 1920x1080 --fps 30`|
|`--start`|开始录制（后台持续）|`recorder --start --output out.mp4`|
|`--stop`|停止当前录制并落盘|`recorder --stop`|
|`--status`|在录制中，输出当前录制状态与性能指标（JSON）|`recorder --status`|


#### 3.2.3 状态输出约定（供性能采集）

执行 `--status` 时，程序须向标准输出打印一行 JSON，格式如下（评测脚本据此读取内存/CPU/帧率）：

```json
{"state":"recording","duration_sec":12,"frames_written":360,"avg_fps":30.0,"mem_mb":512,"cpu_pct":18}
```

- `state`：`idle` 或 `recording`。

- `mem_mb`：当前进程内存占用（MB）。

- `cpu_pct`：当前 CPU 占用（%）。

- 未在录制时也须输出合法 JSON（`state:"idle"`）。

#### 3.2.4 CLI 验收底线

- 支持 `--version`、`--record --duration N`、`--start`、`--stop`、`--status` 五个子命令即可满足自动化评测要求；其余参数按需实现。

- 退出码约定：成功返回 0，失败返回非 0 并打印错误信息。

  

## 四、进阶模块（选做，按难度自选）

### ★★ 进阶级

- **悬浮控制条**：录制中提供一个置顶的悬浮条，包含暂停/继续、截图、停止、实时计时等操作，且可拖动。

- **摄像头画中画**：录制屏幕的同时，把摄像头画面以可拖动的小窗叠加到录制画面中。

- **画笔标注**：录制过程中可在屏幕上用画笔标出重点，支持画笔、高亮、橡皮、矩形/箭头等工具，以及颜色、粗细选择；标注内容要能被录进视频。

- **语音识别生成字幕**：从录制视频中提取音频，通过语音识别生成字幕文本与时间轴，导出 文件，并支持在播放器中叠加显示。

- **字幕编辑与烧录**：提供字幕时间轴编辑（增删改、对齐），并支持把字幕直接烧录进画面、导出新的视频文件（硬字幕）。

- **AI 配音 / 旁白**：为视频生成合成语音旁白（音色、语速、音量可调），并与原声混音后输出。

  

## 五、要求

1. **可运行**：交付的程序能在目标平台上正常启动，并完成基础录制流程。

2. **稳定性**：长时间录制、反复开始/停止、异常场景（如磁盘写入失败、设备被占用）下不崩溃、不产生损坏文件。

3. **性能**：录制时对系统的影响在可接受范围内，不因录制导致明显卡顿。

4. **可读性**：代码结构清晰、命名规范、关键逻辑有必要的注释与说明。

5. **独立完成**：核心录制链路（画面采集 → 编码 → 封装落盘）需自己实现或清晰掌握，不能只调用成品录屏库。

## 六、提交与说明

### 6.1 提交物五件套（缺一不可）

#### 6.1.1 git 上提交

- 说明

  |**提交物**|**说明**|
  |---|---|
  |源代码工程(src)|完整可读，含构建文件与全部实现源码。**git上提交**|
  |设计说明文档|模块划分、设计取舍、问题与解决，**git上提交**|
  |ReadMe.md|整体说明，**git上提交**|

  
- 提交格式

  - 目录固定为：`src/`（源码）、`docs/`（设计说明 + 构建/运行说明）

    ```plaintext
    ClassExamProject
        |
    wpsrecorder/
        ├── src/                 # 源代码与工程文件（必交）
        ├── docs/                # 设计说明 + 构建/运行说明（必交）
        ├── docs/CMakeLists.txt  #工程构建
        └── ReadMe.md            # 整体说明
    
    ```

    

#### 6.1.2 exe和 clie提交

- 加入wps协作的团队

  - [https://wpsplus.com/join/guhss2f?invtoken=d3BzKFJPT0Q1VlEp](https://wpsplus.com/join/guhss2f?invtoken=d3BzKFJPT0Q1VlEp)

         邀请你加入「金山办公软件有限公司\|28届华中农业大学」，一起文档协作

- 以自己的名字把下面的内容打包成压缩包, 要求zip格式。例如  zhangsan.zip，提交到上述团队中

  |**提交物**|**说明**|
  |---|---|
  |可运行程序（exe）|编译好的 GUI 可执行程序，**指定位置提交，不可提交git上,必须叫做wpsrecorder.exe**|
  |命令行接口（CLI）|供自动化评测调用，**指定位置提交，不可提交git上，必须叫wpsrecorder\_cli.exe**|
  |录制样片(sample)|至少一段真实录制成品视频，3分钟以内，**指定位置提交，不可提交git上**|

  
- 提交格式

  ```plaintext
  zhangsan.zip (说明：自己名字拼音缩写)
      ├── exe_cli/          # wpsrecorder.exe和wpsrecorder_cli.exe工程提交位置,双击可直接运行
      ├── sample/           # 至少一段真实录制成品视频，3分钟以内
  ```

### 6.2 禁止事项

- 套用现成录屏软件完整源码或「一键录屏」成品封装。

- 提交无法编译、无法运行且无法自证核心链路的工程。

- 抄袭他人代码（将做相似度检测）。

- 未提供 CLI 或 CLI 无法被脚本调用（进入人工复核）。

  

  项目提交截止日期：12.12  ,项目放到git仓库的ClassExamProject目录下

  

