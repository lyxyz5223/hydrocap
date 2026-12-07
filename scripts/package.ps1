<#
.SYNOPSIS
    把 wpsrecorder 打成分发形态：免安装压缩包 + 安装包。

.DESCRIPTION
    只产出"程序本体"的两种分发形态，两样都落在 pack/ 里：

        pack\wpsrecorder-<版本>-win64.zip        免安装（解压即用，双击 exe 就能录）
        pack\wpsrecorder-<版本>-setup.exe        Windows 安装包（快捷方式可选 + 卸载项）

    pack\ 里只有产物和"一个"中间物目录 pack\work\：构建树 pack\work\build、
    组装树 pack\work\stage、安装包资源 pack\work\assets、三处验证
    pack\work\verify\{zip,smoke,install}。脚本放在 scripts\，不混进 pack\。
    项目根目录除此之外不新增任何东西。

    中途不做任何"演示素材"的录制：交付内容由使用者自己决定。

.PARAMETER Version
    版本号，写进文件名与安装包的显示名。默认从编出来的 CLI 里读（--version）。

.PARAMETER SkipBuild
    跳过配置与构建，直接用 pack\work\build 里已有的 Release 产物（调样式时省时间）。

.PARAMETER Reconfigure
    强制重新跑一遍 cmake 配置（改了 CMakeLists 或换工具链之后用）。

.PARAMETER QtRoot / FfmpegRoot / CMake / VsPath / NsisPath
    显式指定工具链位置；不给就按本机默认与 PATH 猜。

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\package.ps1

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\package.ps1 -SkipBuild -Version 0.1.0
#>
[CmdletBinding()]
param(
    [string]$Version = '',
    [switch]$SkipBuild,
    [switch]$Reconfigure,
    [string]$QtRoot = '',
    [string]$FfmpegRoot = '',
    [string]$CMake = '',
    [string]$VsPath = '',
    [string]$NsisPath = ''
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2.0

# ── 路径 ──────────────────────────────────────────────────────────────
# $PSScriptRoot 是 scripts/；项目根是它的上一层。脚本要能从任何工作目录被调用，
# 所以一律用绝对路径拼，不依赖当前目录。
#
# 目录约定：pack\ 只放打包中间物与产物，不放脚本。
#   pack\work\   唯一的中间物文件夹（构建树、组装树、安装包资源、三处验证）
#   pack\*.zip / *.exe / MANIFEST.txt / package.log   产物与清单
$ScriptDir = $PSScriptRoot
$Root = Split-Path -Parent $ScriptDir
$PackDir = Join-Path $Root 'pack'
$WorkDir = Join-Path $PackDir 'work'
$BuildDir = Join-Path $WorkDir 'build'
$StageDir = Join-Path $WorkDir 'stage'
$AppDir = Join-Path $StageDir 'app'
$AssetDir = Join-Path $WorkDir 'assets'
$VerifyDir = Join-Path $WorkDir 'verify'
$ZipVerifyDir = Join-Path $VerifyDir 'zip'
$InstallVerifyDir = Join-Path $VerifyDir 'install'
$SmokeDir = Join-Path $VerifyDir 'smoke'
$LogPath = Join-Path $PackDir 'package.log'
$ManifestPath = Join-Path $PackDir 'MANIFEST.txt'
$NsiPath = Join-Path $ScriptDir 'wpsrecorder.nsi'
$AssetScript = Join-Path $ScriptDir 'make_assets.py'

$script:StepStart = Get-Date
$script:Lines = New-Object System.Collections.Generic.List[string]

function Write-Step {
    param([string]$Text)
    $stamp = '{0:HH:mm:ss}' -f (Get-Date)
    $line = "[$stamp] $Text"
    Write-Host $line -ForegroundColor Cyan
    $script:Lines.Add($line) | Out-Null
}

function Write-Note {
    param([string]$Text)
    $stamp = '{0:HH:mm:ss}' -f (Get-Date)
    $line = "[$stamp]   $Text"
    Write-Host $line
    $script:Lines.Add($line) | Out-Null
}

function Write-Fail {
    param([string]$Text)
    $stamp = '{0:HH:mm:ss}' -f (Get-Date)
    $line = "[$stamp] [x] $Text"
    Write-Host $line -ForegroundColor Red
    $script:Lines.Add($line) | Out-Null
    $script:Lines | Set-Content -Path $LogPath -Encoding UTF8
    throw $Text
}

function Invoke-Checked {
    param([string]$What, [scriptblock]$Body)
    Write-Note "-> $What"
    $before = Get-Date
    try {
        & $Body
    }
    catch {
        Write-Fail "$What 失败：$($_.Exception.Message)"
    }
    $cost = (Get-Date) - $before
    Write-Note ("   ok（{0:N1} s）" -f $cost.TotalSeconds)
}

# ── 0. 工具链 ────────────────────────────────────────────────────────
Write-Step '[0/6] 解析工具链'

if (-not $VsPath) {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path $vswhere)) { Write-Fail "找不到 vswhere.exe：$vswhere" }
    $VsPath = & $vswhere -latest -products * `
        -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $VsPath) { Write-Fail 'vswhere 没找到带 C++ 工具的 Visual Studio' }
}
Write-Note "Visual Studio: $VsPath"

if (-not $CMake) {
    $found = Get-Command cmake -ErrorAction SilentlyContinue
    if ($found) { $CMake = $found.Source } else { $CMake = 'D:\Softwares\CMake\bin\cmake.exe' }
}
if (-not (Test-Path $CMake)) { Write-Fail "找不到 cmake：$CMake" }

# windeployqt 只看 Qt 安装根，没有就退回本机默认路径；找不到直接失败——
# 少了它打出来的包在别人机器上一启动就是"找不到 Qt6Core.dll"。
if (-not $QtRoot) {
    if ($env:WPSREC_QT_ROOT) { $QtRoot = $env:WPSREC_QT_ROOT } else { $QtRoot = 'D:\Qt\6.7.2\msvc2019_64' }
}
$Windep = Join-Path $QtRoot 'bin\windeployqt.exe'
if (-not (Test-Path $Windep)) { Write-Fail "找不到 windeployqt：$Windep（用 -QtRoot 指定 Qt 安装根）" }
Write-Note "Qt: $QtRoot"

if (-not $FfmpegRoot) {
    if ($env:WPSREC_FFMPEG_ROOT) { $FfmpegRoot = $env:WPSREC_FFMPEG_ROOT } else { $FfmpegRoot = 'E:\C++\Libraries\ffmpeg-shared' }
}
$FfmpegBin = Join-Path $FfmpegRoot 'bin'
if (-not (Test-Path $FfmpegBin)) { Write-Fail "找不到 FFmpeg 的 bin 目录：$FfmpegBin" }
Write-Note "FFmpeg: $FfmpegRoot"

# MSVC 环境：进 DevShell 而不是 call vcvars64.bat——.bat 里给路径加引号再交给
# cmd /c 是一堆转义地雷（VS 装在带空格的 D:\Microsoft Visual Studio\ 下），
# DevShell 把同样的环境变量直接灌进当前进程。
if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    $devShell = Join-Path $VsPath 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll'
    if (-not (Test-Path $devShell)) { Write-Fail "找不到 DevShell：$devShell" }
    Import-Module $devShell
    Enter-VsDevShell -VsInstallPath $VsPath -SkipAutomaticLocation `
        -DevCmdArguments '-arch=x64 -host_arch=x64' -ErrorAction Stop
}
if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) { Write-Fail 'DevShell 起来了但没有 cl.exe' }

# ninja 不在 PATH 上时用 VS 自带的那份（VS 的 CMake 目录里有一份，版本足够新）。
if (-not (Get-Command ninja.exe -ErrorAction SilentlyContinue)) {
    $ninjaDir = Join-Path $VsPath 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja'
    if (Test-Path (Join-Path $ninjaDir 'ninja.exe')) {
        $env:PATH = "$ninjaDir;$env:PATH"
        Write-Note "ninja 取自 VS：$ninjaDir"
    }
}
if (-not (Get-Command ninja.exe -ErrorAction SilentlyContinue)) { Write-Fail '找不到 ninja.exe' }

# NSIS：安装包这一步靠它。找不到就明确告诉用户装什么，不要静默只出一个 zip。
if (-not $NsisPath) {
    $candidates = @(
        (Join-Path ${env:ProgramFiles(x86)} 'NSIS\makensis.exe'),
        (Join-Path $env:ProgramFiles 'NSIS\makensis.exe')
    )
    $hit = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
    if ($hit) { $NsisPath = $hit }
}
if (-not $NsisPath -or -not (Test-Path $NsisPath)) {
    Write-Fail '找不到 makensis.exe（NSIS）；装一下 NSIS 3.x，或用 -NsisPath 指定'
}
Write-Note "NSIS: $NsisPath"

$cmakeVer = (& $CMake --version | Select-Object -First 1)
# cl.exe 不带参数时会把横幅打到 stderr；在 $ErrorActionPreference='Stop' 下
# 直接 2>&1 会被 PowerShell 5.1 当成终止错误，所以交给 cmd 自己重定向。
$clRaw = & cmd.exe /c 'cl 2>&1' | Out-String
$clVer = ($clRaw -split "`r?`n" | Where-Object { $_ -match 'Microsoft|版本|Version' } | Select-Object -First 1)
if (-not $clVer) { $clVer = 'cl.exe（版本未知）' }
Write-Note $cmakeVer
Write-Note ("cl: " + $clVer.Trim())

# ── 1. 配置 ──────────────────────────────────────────────────────────
$CacheFile = Join-Path $BuildDir 'CMakeCache.txt'
$needConfigure = $Reconfigure -or (-not (Test-Path $CacheFile))
if ((-not $needConfigure) -and (Test-Path $CacheFile)) {
    $cached = Select-String -Path $CacheFile -Pattern '^CMAKE_BUILD_TYPE:STRING=' | Select-Object -First 1
    if (-not $cached -or $cached.Line -notmatch 'Release') {
        Write-Note 'pack/build 里不是 Release，重新配置'
        $needConfigure = $true
    }
}

if ($needConfigure) {
    Write-Step '[1/6] 配置 pack/build（Release）'
    # 测试与验证工具不参与分发：-DWPSREC_BUILD_TESTS=OFF 省掉 googletest 的
    # 下载/编译（那部分要 3~5 分钟，且和 exe 一点关系都没有）。
    Invoke-Checked 'cmake configure' {
        & $CMake -S $Root -B $BuildDir -G Ninja `
            -DCMAKE_BUILD_TYPE=Release `
            -DWPSREC_BUILD_TESTS=OFF `
            -DWPSREC_BUILD_TOOLS=OFF `
            -DWPSREC_BUILD_GUI=ON `
            -DWPSREC_WITH_FFMPEG=ON `
            -DWPSREC_FFMPEG_ROOT="$FfmpegRoot" `
            -DWPSREC_QT_ROOT="$QtRoot" | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "cmake 退出码 $LASTEXITCODE" }
    }
}
else {
    Write-Step '[1/6] 配置已存在，跳过'
}

# ── 2. 构建 ──────────────────────────────────────────────────────────
Write-Step '[2/6] 构建 wpsrecorder + wpsrecorder_cli'
if (-not $SkipBuild) {
    Invoke-Checked 'cmake --build' {
        # 只点名两个交付目标：--target 的依赖会被自动带上，但 tests/ 与 tools/
        # 的 40 多个可执行文件不会被编，时间省一半以上。
        & $CMake --build $BuildDir --config Release --target wpsrecorder wpsrecorder_cli --parallel | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "构建失败，退出码 $LASTEXITCODE" }
    }
}

$BuiltGui = Get-ChildItem -Path $BuildDir -Recurse -Filter 'wpsrecorder.exe' |
    Where-Object { $_.FullName -notmatch '\\(tests|tools)\\' } | Select-Object -First 1
$BuiltCli = Get-ChildItem -Path $BuildDir -Recurse -Filter 'wpsrecorder_cli.exe' | Select-Object -First 1
if (-not $BuiltGui) { Write-Fail "pack/build 里没有 wpsrecorder.exe（先跑一次不带 -SkipBuild 的）" }
if (-not $BuiltCli) { Write-Fail "pack/build 里没有 wpsrecorder_cli.exe" }
Write-Note ("gui: {0} ({1:N1} KB)" -f $BuiltGui.FullName, ($BuiltGui.Length / 1KB))
Write-Note ("cli: {0} ({1:N1} KB)" -f $BuiltCli.FullName, ($BuiltCli.Length / 1KB))

if (-not $Version) {
    $probe = & $BuiltCli.FullName --version 2>&1
    if ($probe -match 'wpsrecorder\s+(\d+\.\d+\.\d+)') { $Version = $Matches[1] }
    else { $Version = '0.0.0' }
}
Write-Note "版本：$Version"

$ZipPath = Join-Path $PackDir ("wpsrecorder-$Version-win64.zip")
$SetupPath = Join-Path $PackDir ("wpsrecorder-$Version-setup.exe")

# ── 3. 暂存 + 运行时依赖 ─────────────────────────────────────────────
Write-Step '[3/6] 组装 stage\app'
if (Test-Path $AppDir) { Remove-Item $AppDir -Recurse -Force }
New-Item -ItemType Directory -Path $AppDir -Force | Out-Null

Copy-Item $BuiltGui.FullName (Join-Path $AppDir 'wpsrecorder.exe') -Force
Copy-Item $BuiltCli.FullName (Join-Path $AppDir 'wpsrecorder_cli.exe') -Force

# Qt 的 DLL 与插件由 windeployqt 按 exe 的实际 import 表挑，比自己列清单可靠：
# 漏一个 platforms\qwindows.dll 的表现是"窗口不出来、进程秒退、什么都不打印"。
Invoke-Checked 'windeployqt' {
    & $Windep --release --no-translations --compiler-runtime --dir "$AppDir" `
        (Join-Path $AppDir 'wpsrecorder.exe') | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "windeployqt 退出码 $LASTEXITCODE" }
}

# CLI 不链接 Qt，但 windeployqt 会把 GUI 用到的那套 DLL 放在同一个目录里——
# 两个 exe 同级，Windows 的加载器按 exe 所在目录找，CLI 也能受益。这里不再对
# CLI 单独跑一遍。

# FFmpeg 只拷这五个：封装/编码/转换/重采样各一个，加 avutil。avfilter/avdevice
# 没用到，带上只是让包多 20 MB。
$ffmpegDlls = @('avcodec-62.dll', 'avformat-62.dll', 'avutil-60.dll', 'swscale-9.dll', 'swresample-6.dll')
foreach ($dll in $ffmpegDlls) {
    $src = Join-Path $FfmpegBin $dll
    if (-not (Test-Path $src)) { Write-Fail "缺少 FFmpeg 运行库：$src" }
    Copy-Item $src (Join-Path $AppDir $dll) -Force
}

# windeployqt --compiler-runtime 在新版 Qt 上拷的是 vc_redist.x64.exe（安装器，
# 24 MB，还要用户点下一步）。要的是"解压就能跑"，所以换成运行库本体：这几个
# 是 VC++ 2015-2022 x64 运行时的实际文件，合计约 1 MB，直接从系统目录拿——
# 编译机装了 VS，System32 里的版本就是随 VS 发布的那一份。
$vcRedist = Join-Path $AppDir 'vc_redist.x64.exe'
if (Test-Path $vcRedist) { Remove-Item $vcRedist -Force }
$vcRuntime = @('vcruntime140.dll', 'vcruntime140_1.dll', 'msvcp140.dll', 'msvcp140_1.dll',
    'msvcp140_2.dll', 'msvcp140_atomic_wait.dll', 'msvcp140_codecvt_ids.dll')
foreach ($dll in $vcRuntime) {
    $src = Join-Path $env:SystemRoot ('System32\' + $dll)
    if (Test-Path $src) { Copy-Item $src (Join-Path $AppDir $dll) -Force }
}
if (-not (Test-Path (Join-Path $AppDir 'vcruntime140.dll'))) {
    Write-Fail '没有拿到 vcruntime140.dll，目标机可能缺 VC++ 运行时'
}

$readme = Join-Path $AppDir 'README.txt'
$readmeBody = @"
wpsrecorder $Version - Windows 桌面录屏（GUI + CLI）
==================================================

运行环境：Windows 10 1903 及以上（WGC 抓屏要求）；不需要装 Qt、FFmpeg 或 Visual Studio。
免安装：解压到任意目录，双击 wpsrecorder.exe 即可（卸载 = 删掉这个目录）。
安装版：运行 wpsrecorder-$Version-setup.exe，装到当前用户的
        %LOCALAPPDATA%\Programs\wpsrecorder，并在开始菜单与桌面建快捷方式，
        控制面板/设置里会出现卸载项。

图形界面（wpsrecorder.exe）
  - 选目标（显示器 / 自定义区域 / 某个窗口）、帧率、分辨率、音源、容器，点"开始录制"。
  - 录制时主窗口收起、右下角留一个悬浮条（计时 + 暂停 + 停止）。
  - 停止后自动打开播放器页并展开剪辑面板：设入点/出点、导出片段；左侧"录制历史"可换文件。
  - 设置（输出目录、分辨率、帧率、音源、点击光圈颜色等）落在
    %LOCALAPPDATA%\wpsrec\wpsrecorder\settings.ini，重启后仍然生效。

命令行（wpsrecorder_cli.exe）
  wpsrecorder_cli.exe --record --output D:\rec\a.mp4 --fps 60 --res 1920x1080 --duration 10
  wpsrecorder_cli.exe --status                      查看当前会话状态（单行 JSON）
  wpsrecorder_cli.exe --stop                        停止正在进行的录制
  wpsrecorder_cli.exe --recover --dir D:\rec        给上次异常退出留下的 .part 收尾
  wpsrecorder_cli.exe --trim --input a.mp4 --begin 5 --end 20 --output b.mp4
  wpsrecorder_cli.exe --split --input a.mp4 --at 30 --at 60 --out-dir parts
  wpsrecorder_cli.exe --join --input p1.mp4 --input p2.mp4 --output c.mp4
  wpsrecorder_cli.exe --version / --help            版本与全部参数

  退出码：0 成功、1 内部错误、2 参数错误、3 环境不可用、4 已是录制中、5 文件已存在、130 被 Ctrl+C 中断。

性能：整屏 1080p60 录制时裁剪、缩放与 BGRA→NV12 都在 GPU 上完成（WGC 走
ID3D11VideoProcessor），一台 18 逻辑核的机器上整机 CPU 约 1.5%。
"@
# Notepad 在 Win10 上按 ANSI 猜编码，带 BOM 才不会把中文显示成乱码。
[System.IO.File]::WriteAllText($readme, $readmeBody, (New-Object System.Text.UTF8Encoding($true)))

$appFiles = Get-ChildItem -Path $AppDir -Recurse -File
Write-Note ("app 共 {0} 个文件，{1:N1} MB" -f $appFiles.Count, (($appFiles | Measure-Object Length -Sum).Sum / 1MB))
foreach ($must in @('wpsrecorder.exe', 'wpsrecorder_cli.exe', 'README.txt', 'Qt6Core.dll', 'Qt6Widgets.dll',
        'Qt6Multimedia.dll', 'platforms\qwindows.dll', 'avcodec-62.dll', 'avformat-62.dll',
        'swscale-9.dll', 'swresample-6.dll', 'avutil-60.dll')) {
    if (-not (Test-Path (Join-Path $AppDir $must))) { Write-Fail "stage\app 缺少 $must" }
}
Write-Note '依赖齐全（Qt 平台插件与 FFmpeg 五个 DLL 都在）'

# ── 4. 免安装压缩包 ──────────────────────────────────────────────────
Write-Step '[4/6] 生成免安装压缩包'
if (Test-Path $ZipPath) { Remove-Item $ZipPath -Force }
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
# 不用 ZipFile::CreateFromDirectory：.NET Framework 的实现按 Path.DirectorySeparatorChar
# 拼条目名，压出来是 "wpsrecorder\wpsrecorder.exe"。zip 规范要求正斜杠，资源管理器与
# 7-Zip 能容忍反斜杠，但 Linux 的 unzip / Python zipfile 会把它当成文件名里的一个
# 普通字符，解出来是一堆没有目录的怪文件。自己遍历，条目名统一换成正斜杠。
#
# 顶层放一个 wpsrecorder\ 目录：解压到桌面不会把 50 多个 DLL 撒一地。
$zipRootName = 'wpsrecorder'
$zip = [System.IO.Compression.ZipFile]::Open($ZipPath, [System.IO.Compression.ZipArchiveMode]::Create)
try {
    foreach ($file in (Get-ChildItem -Path $AppDir -Recurse -File | Sort-Object FullName)) {
        $relative = $file.FullName.Substring($AppDir.Length + 1).Replace('\', '/')
        $entryName = $zipRootName + '/' + $relative
        # 条目手工建：CreateEntryFromFile 建完就把该条目打开写入了，之后再设
        # LastWriteTime 会抛 "Cannot modify entry in Create mode"。先建条目、设时间、
        # 再自己拷内容，解压出来的时间戳才和源文件一致。
        $entry = $zip.CreateEntry($entryName, [System.IO.Compression.CompressionLevel]::Optimal)
        $entry.LastWriteTime = $file.LastWriteTime
        $outStream = $entry.Open()
        try {
            $inStream = [System.IO.File]::OpenRead($file.FullName)
            try { $inStream.CopyTo($outStream) } finally { $inStream.Dispose() }
        }
        finally { $outStream.Dispose() }
    }
}
finally { $zip.Dispose() }
$zipInfo = Get-Item $ZipPath
Write-Note ("{0}：{1:N1} MB" -f $zipInfo.Name, ($zipInfo.Length / 1MB))

# ── 5. 安装包 ────────────────────────────────────────────────────────
Write-Step '[5/6] 生成安装包（NSIS）'
if (-not (Test-Path $NsiPath)) { Write-Fail "缺少 NSIS 脚本：$NsiPath" }

# 位图与图标是"生成出来的中间物"，落在 pack\work\assets；缺了就现场生成，
# 不要求使用者先记住一条 python 命令。
# 注意外层 @()：StrictMode 2.0 下，管道命中 0 或 1 个对象时结果不是数组，直接取 .Count 会报错。
$assetsMissing = @(@('welcome.bmp', 'wpsrecorder.ico') | Where-Object { -not (Test-Path (Join-Path $AssetDir $_)) })
if ($assetsMissing.Count -gt 0) {
    if (-not (Test-Path $AssetScript)) { Write-Fail "缺少资源生成脚本：$AssetScript" }
    Write-Note ("缺少安装包资源 {0}，用 make_assets.py 生成" -f ($assetsMissing -join ', '))
    $python = Get-Command python -ErrorAction SilentlyContinue
    if (-not $python) { Write-Fail '生成安装包资源需要 Python + Pillow（pip install pillow）' }
    Invoke-Checked 'make_assets.py' {
        & $python.Source $AssetScript $AssetDir | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "make_assets.py 退出码 $LASTEXITCODE" }
    }
}
foreach ($asset in 'welcome.bmp', 'wpsrecorder.ico') {
    if (-not (Test-Path (Join-Path $AssetDir $asset))) {
        Write-Fail ("安装包资源仍然缺失：{0}" -f (Join-Path $AssetDir $asset))
    }
}
if (Test-Path $SetupPath) { Remove-Item $SetupPath -Force }

# makensis 只认带 BOM 的 UTF-8：脚本里全是中文注释，缺 BOM 会直接报
# "Bad text encoding ...:1"。编辑器（包括这次改脚本用到的工具）常常把 BOM 抹掉，
# 所以在编译前补一次，而不是等用户看到那句没人看得懂的报错。
$nsiBytes = [System.IO.File]::ReadAllBytes($NsiPath)
if ($nsiBytes.Length -lt 3 -or $nsiBytes[0] -ne 0xEF -or $nsiBytes[1] -ne 0xBB -or $nsiBytes[2] -ne 0xBF) {
    Write-Note "wpsrecorder.nsi 少了 UTF-8 BOM，已自动补上（否则 makensis 报 Bad text encoding）"
    [System.IO.File]::WriteAllBytes($NsiPath, ([byte[]](0xEF, 0xBB, 0xBF) + $nsiBytes))
}

Invoke-Checked 'makensis' {
    & $NsisPath /V2 "/DAPP_VERSION=$Version" "/DSOURCE_DIR=$AppDir" "/DOUT_FILE=$SetupPath" "/DASSET_DIR=$AssetDir" $NsiPath | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "makensis 退出码 $LASTEXITCODE" }
}
if (-not (Test-Path $SetupPath)) { Write-Fail "安装包没生成：$SetupPath" }
$setupInfo = Get-Item $SetupPath
Write-Note ("{0}：{1:N1} MB" -f $setupInfo.Name, ($setupInfo.Length / 1MB))

# ── 6. 验证两种分发 ──────────────────────────────────────────────────
Write-Step '[6/6] 验证（解压能跑 + 安装能跑）'
$savedPath = $env:PATH
$savedTemp = $env:TEMP
try {
    $env:PATH = "$env:SystemRoot\system32;$env:SystemRoot"
    $smokeDir = $SmokeDir
    if (Test-Path $smokeDir) { Remove-Item $smokeDir -Recurse -Force }
    New-Item -ItemType Directory -Path $smokeDir -Force | Out-Null
    $env:TEMP = $smokeDir
    $env:TMP = $smokeDir

    # (a) 压缩包：解压、条目名不能有反斜杠、直接跑
    if (Test-Path $ZipVerifyDir) { Remove-Item $ZipVerifyDir -Recurse -Force }
    [System.IO.Compression.ZipFile]::ExtractToDirectory($ZipPath, $ZipVerifyDir)
    $entries = [System.IO.Compression.ZipFile]::OpenRead($ZipPath)
    try {
        $top = $entries.Entries | ForEach-Object { ($_.FullName -split '/')[0] } | Sort-Object -Unique
        if (($top -join ',') -ne $zipRootName) {
            Write-Fail "zip 顶层应为 $zipRootName，实际：$($top -join ', ')"
        }
        $bad = $entries.Entries | Where-Object { $_.FullName.Contains('\') } | Select-Object -First 1
        if ($bad) { Write-Fail "zip 里有反斜杠路径：$($bad.FullName)" }
        Write-Note ("zip 结构 OK：顶层 {0}，共 {1} 个条目" -f $zipRootName, $entries.Entries.Count)
    }
    finally { $entries.Dispose() }

    $unpacked = Join-Path $ZipVerifyDir $zipRootName
    Push-Location $unpacked
    try {
        $v = & (Join-Path $unpacked 'wpsrecorder_cli.exe') --version 2>&1
        if ($LASTEXITCODE -ne 0) { Write-Fail "解压后的 cli 跑不起来：$v" }
        Write-Note ("解压后 cli --version: " + ($v -join ' '))

        $smokeOut = Join-Path $smokeDir 'unzip-smoke.mp4'
        & (Join-Path $unpacked 'wpsrecorder_cli.exe') --record --fps 30 --res 1280x720 `
            --duration 3 --output $smokeOut | Out-Host
        if ($LASTEXITCODE -ne 0) { Write-Fail "解压版录制失败，退出码 $LASTEXITCODE" }
        if (-not (Test-Path $smokeOut)) { Write-Fail '解压版没产出文件' }
        Write-Note ("解压版录制成功：{0:N0} KB" -f ((Get-Item $smokeOut).Length / 1KB))
    }
    finally { Pop-Location }

    # (b) 安装包：静默装到 pack\work\verify\install，跑起来，再静默卸载
    if (Test-Path $InstallVerifyDir) { Remove-Item $InstallVerifyDir -Recurse -Force }
    New-Item -ItemType Directory -Path $InstallVerifyDir -Force | Out-Null
    $installTarget = Join-Path $InstallVerifyDir 'app'
    # /S 静默、/D 指定目录（NSIS 要求 /D 放在最后且不加引号，所以路径里不能有空格）
    $installer = Start-Process -FilePath $SetupPath -ArgumentList @('/S', "/D=$installTarget") -Wait -PassThru
    if ($installer.ExitCode -ne 0) { Write-Fail "安装包静默安装失败，退出码 $($installer.ExitCode)" }
    $installedCli = Join-Path $installTarget 'wpsrecorder_cli.exe'
    if (-not (Test-Path $installedCli)) { Write-Fail "安装后没找到 $installedCli" }
    $iv = & $installedCli --version 2>&1
    if ($LASTEXITCODE -ne 0) { Write-Fail "安装后的 cli 跑不起来：$iv" }
    Write-Note ("安装后 cli --version: " + ($iv -join ' '))

    $installedGui = Join-Path $installTarget 'wpsrecorder.exe'
    $gui = Start-Process -FilePath $installedGui -WorkingDirectory $installTarget -PassThru
    Start-Sleep -Seconds 5
    if ($gui.HasExited) { Write-Fail "安装后的 GUI 启动后立刻退出（退出码 $($gui.ExitCode)），大概率缺 DLL" }
    Write-Note '安装后 GUI 启动正常（进程存活 5 s）'
    Stop-Process -Id $gui.Id -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 500

    $uninstaller = Join-Path $installTarget 'uninstall.exe'
    if (-not (Test-Path $uninstaller)) { Write-Fail '安装目录里没有 uninstall.exe' }
    $un = Start-Process -FilePath $uninstaller -ArgumentList @('/S') -Wait -PassThru
    if ($un.ExitCode -ne 0) { Write-Fail "静默卸载失败，退出码 $($un.ExitCode)" }
    Start-Sleep -Milliseconds 800
    if (Test-Path (Join-Path $installTarget 'wpsrecorder.exe')) { Write-Fail '卸载后 wpsrecorder.exe 还在' }
    Write-Note '静默卸载 OK'
}
finally {
    $env:PATH = $savedPath
    $env:TEMP = $savedTemp
    $env:TMP = $savedTemp
}

# ── 清单 ─────────────────────────────────────────────────────────────
$hashLines = Get-ChildItem $AppDir -Recurse -File |
    Sort-Object FullName |
    ForEach-Object {
        $rel = $_.FullName.Substring($AppDir.Length + 1)
        $hash = (Get-FileHash $_.FullName -Algorithm SHA256).Hash
        '  {0,-40} {1,10:N0} B  {2}' -f $rel, $_.Length, $hash
    }
$elapsed = (Get-Date) - $script:StepStart
$manifest = @"
wpsrecorder 分发包清单
======================
生成时间：{0:yyyy-MM-dd HH:mm:ss}
生成方式：pack\package.ps1
版本    ：{1}
免安装包：{2}（{3:N1} MB）
安装包  ：{4}（{5:N1} MB）
用时    ：{6:N1} 分钟

内容（两种分发共用同一份 stage\app，{7} 个文件）：
{8}

验证结论：
  1. zip 可以解压，条目路径全是正斜杠，顶层只有 {9}\
  2. 解压出来的 wpsrecorder_cli.exe --version 正常，真录 3 秒出片
  3. 安装包 /S 静默安装到指定目录，cli 与 GUI 都能起来
  4. uninstall.exe /S 能把装好的文件卸干净
"@ -f (Get-Date), $Version, $zipInfo.Name, ($zipInfo.Length / 1MB),
    $setupInfo.Name, ($setupInfo.Length / 1MB), $elapsed.TotalMinutes,
    $appFiles.Count, ($hashLines -join "`r`n"), $zipRootName
[System.IO.File]::WriteAllText($ManifestPath, $manifest, (New-Object System.Text.UTF8Encoding($true)))
$script:Lines | Set-Content -Path $LogPath -Encoding UTF8

Write-Step '完成'
Write-Note "免安装包：$ZipPath"
Write-Note "安装包  ：$SetupPath"
Write-Note "清    单：$ManifestPath"
Write-Note "日    志：$LogPath"
exit 0
