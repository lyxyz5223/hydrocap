<#
.SYNOPSIS
    把 wpsrecorder 打成分发形态：免安装压缩包 + 安装包。

.DESCRIPTION
    支持按“布局”和“组件”两个维度打包：

      -Layout together   GUI 与 CLI 放在同一个 zip / 同一个安装包里（默认）
      -Layout separate   GUI 与 CLI 各自一个 zip、各自一个安装包
      -Components both   同时打 GUI 与 CLI（默认）
      -Components gui    只打 wpsrecorder.exe
      -Components cli    只打 wpsrecorder_cli.exe

    默认等价于：-Layout together -Components both。

    GUI 不依赖 CLI（CMake 只链接 runtime/ipc/codec，不链接 wpsrec::cli），
    所以只打 GUI 时不需要把 wpsrecorder_cli.exe 放进包里。

    产物落在 pack\：

        wpsrecorder-<版本>-win64.zip             合包免安装
        wpsrecorder-<版本>-setup.exe             合包安装包
        wpsrecorder-gui-<版本>-win64.zip         分包：仅 GUI
        wpsrecorder-cli-<版本>-win64.zip         分包：仅 CLI

    中间物都在 pack\work\：build、stage\<包名>、assets、verify。脚本自身在
    scripts\，不混进 pack\。

.PARAMETER Version
    版本号，写进文件名与安装包的显示名。不给时优先从 CLI 的 --version 读，
    没有 CLI 时从 CMakeLists.txt 的 project(VERSION) 读。

.PARAMETER SkipBuild
    跳过配置与构建，直接用 pack\work\build 里已有的 Release 产物。

.PARAMETER Reconfigure
    强制重新跑一遍 cmake 配置。

.PARAMETER QtRoot / FfmpegRoot / CMake / VsPath / NsisPath
    显式指定工具链位置；不给就按本机默认与 PATH 猜。

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\package.ps1

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\package.ps1 -Layout separate -Components both

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\package.ps1 -Components cli -SkipBuild

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\package.ps1 -Components gui -Version 0.1.0
#>
[CmdletBinding()]
param(
    [ValidateSet('together', 'separate')]
    [string]$Layout = 'together',
    [ValidateSet('both', 'gui', 'cli')]
    [string]$Components = 'both',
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

# ── 参数归一化 ────────────────────────────────────────────────────────
$WantGui = $Components -ne 'cli'
$WantCli = $Components -ne 'gui'
$Split = ($Layout -eq 'separate') -and $WantGui -and $WantCli
$LayoutName = if ($Split) { 'separate' } else { 'together' }
if (($Layout -eq 'separate') -and -not $Split) {
    Write-Warning '-Layout separate 只在同时打包 GUI 与 CLI 时生效；当前只选了一个组件，按单个包处理。'
}

# ── 路径 ──────────────────────────────────────────────────────────────
$ScriptDir = $PSScriptRoot
$Root = Split-Path -Parent $ScriptDir
$PackDir = Join-Path $Root 'pack'
$WorkDir = Join-Path $PackDir 'work'
$BuildDir = Join-Path $WorkDir 'build'
$StageDir = Join-Path $WorkDir 'stage'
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
Write-Note ("打包布局：{0}；组件：{1}" -f $LayoutName, $Components)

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

if (-not $QtRoot) {
    if ($env:WPSREC_QT_ROOT) { $QtRoot = $env:WPSREC_QT_ROOT } else { $QtRoot = 'D:\Qt\6.7.2\msvc2019_64' }
}
$Windep = Join-Path $QtRoot 'bin\windeployqt.exe'
if ($WantGui -and -not (Test-Path $Windep)) {
    Write-Fail "找不到 windeployqt：$Windep（用 -QtRoot 指定 Qt 安装根）"
}
if ($WantGui) { Write-Note "Qt: $QtRoot" }

if (-not $FfmpegRoot) {
    if ($env:WPSREC_FFMPEG_ROOT) { $FfmpegRoot = $env:WPSREC_FFMPEG_ROOT } else { $FfmpegRoot = 'E:\C++\Libraries\ffmpeg-shared' }
}
$FfmpegBin = Join-Path $FfmpegRoot 'bin'
if (-not (Test-Path $FfmpegBin)) { Write-Fail "找不到 FFmpeg 的 bin 目录：$FfmpegBin" }
Write-Note "FFmpeg: $FfmpegRoot"

if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    $devShell = Join-Path $VsPath 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll'
    if (-not (Test-Path $devShell)) { Write-Fail "找不到 DevShell：$devShell" }
    Import-Module $devShell
    Enter-VsDevShell -VsInstallPath $VsPath -SkipAutomaticLocation `
        -DevCmdArguments '-arch=x64 -host_arch=x64' -ErrorAction Stop
}
if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) { Write-Fail 'DevShell 起来了但没有 cl.exe' }

if (-not (Get-Command ninja.exe -ErrorAction SilentlyContinue)) {
    $ninjaDir = Join-Path $VsPath 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja'
    if (Test-Path (Join-Path $ninjaDir 'ninja.exe')) {
        $env:PATH = "$ninjaDir;$env:PATH"
        Write-Note "ninja 取自 VS：$ninjaDir"
    }
}
if (-not (Get-Command ninja.exe -ErrorAction SilentlyContinue)) { Write-Fail '找不到 ninja.exe' }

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
$clRaw = & cmd.exe /c 'cl 2>&1' | Out-String
$clVer = ($clRaw -split "`r?`n" | Where-Object { $_ -match 'Microsoft|版本|Version' } | Select-Object -First 1)
if (-not $clVer) { $clVer = 'cl.exe（版本未知）' }
Write-Note $cmakeVer
Write-Note ("cl: " + $clVer.Trim())

# ── 1. 配置 ──────────────────────────────────────────────────────────
# 配置变了必须连对象文件一起清：ninja 不比较编译命令行，旧编译参数（Debug / 不同 GUI
# 开关 / 换 Qt 或 FFmpeg 根）留下的 .obj 会被直接链进新 exe，MSVC 的 Debug/Release
# ABI 不同（_ITERATOR_DEBUG_LEVEL 改 std::string 布局），混链出来的是启动即崩的包。
# 踩过一次：Release CLI 一启动 0xC0000005，冒烟才拦住。
$CacheFile = Join-Path $BuildDir 'CMakeCache.txt'
$StampFile = Join-Path $BuildDir 'wpsrec-package.cfg'
$guiFlag = if ($WantGui) { 'ON' } else { 'OFF' }
$wantStamp = 'Release' + "`nGUI=$guiFlag" + "`nQt=$QtRoot" + "`nFFmpeg=$FfmpegRoot"
$configureArgs = @(
    '-S', $Root, '-B', $BuildDir, '-G', 'Ninja',
    '-DCMAKE_BUILD_TYPE=Release',
    '-DWPSREC_BUILD_TESTS=OFF',
    '-DWPSREC_BUILD_TOOLS=OFF',
    "-DWPSREC_BUILD_GUI=$guiFlag",
    '-DWPSREC_WITH_FFMPEG=ON',
    "-DWPSREC_FFMPEG_ROOT=$FfmpegRoot"
)
# 只打 CLI 时不传 Qt 根：src/gui 根本不参与配置，Qt 也就不是构建前提。
if ($WantGui) { $configureArgs += "-DWPSREC_QT_ROOT=$QtRoot" }

$needConfigure = $Reconfigure -or (-not (Test-Path $CacheFile)) `
    -or (-not (Test-Path (Join-Path $BuildDir 'build.ninja'))) `
    -or (-not (Test-Path (Join-Path $BuildDir 'CMakeFiles/rules.ninja')))
if (-not $needConfigure) {
    $stampNow = if (Test-Path $StampFile) { (Get-Content $StampFile -Raw) } else { '' }
    if ($stampNow.Trim() -cne $wantStamp.Trim()) {
        Write-Note 'pack/build 与本次配置不一致（构建类型 / GUI / Qt / FFmpeg 根），清掉重配'
        $needConfigure = $true
    }
}

if ($needConfigure) {
    if (Test-Path $BuildDir) {
        Write-Note "清掉 pack/build（旧对象与新编译参数不同，ninja 不会自动重编）"
        Remove-Item $BuildDir -Recurse -Force
    }
    Write-Step '[1/6] 配置 pack/build（Release）'
    Invoke-Checked 'cmake configure' {
        & $CMake @configureArgs | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "cmake 退出码 $LASTEXITCODE" }
        if (-not (Test-Path (Join-Path $BuildDir 'CMakeFiles/rules.ninja'))) {
            throw 'cmake 配置后缺少 CMakeFiles/rules.ninja'
        }
    }
    Set-Content -Path $StampFile -Value $wantStamp -Encoding utf8
}
else {
    Write-Step '[1/6] 配置已存在，增量刷新'
    # 不能只靠 ninja 的“Re-running CMake”：新增目标/规则时，ninja 在本次调用里
    # 重新生成 build.ninja 后仍会报 unknown build rule（例如新加的 wpsrec_media）。
    # 先显式配置一遍，把 build.ninja 和 CMakeFiles/rules.ninja 都刷新好再构建。
    Invoke-Checked 'cmake configure' {
        & $CMake @configureArgs | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "cmake 退出码 $LASTEXITCODE" }
    }
}

# ── 2. 构建 ──────────────────────────────────────────────────────────
$targets = @()
if ($WantGui) { $targets += 'wpsrecorder' }
if ($WantCli) { $targets += 'wpsrecorder_cli' }
$targetText = $targets -join ' + '
Write-Step "[2/6] 构建 $targetText"
if (-not $SkipBuild) {
    Invoke-Checked 'cmake --build' {
        & $CMake --build $BuildDir --config Release --target $targets --parallel | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "构建失败，退出码 $LASTEXITCODE" }
    }
}

$BuiltGui = $null
$BuiltCli = $null
if ($WantGui) {
    $BuiltGui = Get-ChildItem -Path $BuildDir -Recurse -Filter 'wpsrecorder.exe' |
        Where-Object { $_.FullName -notmatch '\\(tests|tools)\\' } | Select-Object -First 1
    if (-not $BuiltGui) { Write-Fail "pack/build 里没有 wpsrecorder.exe（先跑一次不带 -SkipBuild 的）" }
    Write-Note ("gui: {0} ({1:N1} KB)" -f $BuiltGui.FullName, ($BuiltGui.Length / 1KB))
}
if ($WantCli) {
    $BuiltCli = Get-ChildItem -Path $BuildDir -Recurse -Filter 'wpsrecorder_cli.exe' | Select-Object -First 1
    if (-not $BuiltCli) { Write-Fail "pack/build 里没有 wpsrecorder_cli.exe（先跑一次不带 -SkipBuild 的）" }
    Write-Note ("cli: {0} ({1:N1} KB)" -f $BuiltCli.FullName, ($BuiltCli.Length / 1KB))
}

if (-not $Version) {
    if ($BuiltCli) {
        $probe = & $BuiltCli.FullName --version 2>&1
        if ($probe -match 'wpsrecorder\s+(\d+\.\d+\.\d+)') { $Version = $Matches[1] }
    }
    if (-not $Version) {
        $projectText = Get-Content -Path (Join-Path $Root 'CMakeLists.txt') -Raw
        if ($projectText -match 'project\([^)]*VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)') {
            $Version = $Matches[1]
        }
        else {
            $Version = '0.0.0'
        }
    }
}
# 版本号要进文件名（wpsrecorder-<版本>-win64.zip）、makensis 的 /D 宏和 NSI 的
# VIProductVersion（它要求恰好四段数字）。显式传参写错（"1.0"、"1.0.0 beta"、"v1.0.0"）
# 时，错误会拖到第 5/6 步的 makensis 才爆，前面几分钟的构建全白做——所以在这里就拦住。
if ($Version -notmatch '^\d+\.\d+\.\d+$') {
    Write-Fail "版本号必须是三段数字（如 0.1.0），当前是 '$Version'"
}
Write-Note "版本：$Version"

# ── 包定义 ───────────────────────────────────────────────────────────
function New-PackageDefinition {
    param(
        [string]$Key,
        [string]$RootName,
        [string]$Suffix,
        [bool]$HasGui,
        [bool]$HasCli
    )
    $base = if ($Suffix) { "wpsrecorder-$Suffix-$Version" } else { "wpsrecorder-$Version" }
    $stage = Join-Path $StageDir $Key
    # Windows PowerShell 5.1 不允许在哈希表字面量里直接写 if 语句作为值，先算出来。
    $display = if ($HasGui) { 'wpsrecorder 屏幕录制' } else { 'wpsrecorder 命令行' }
    $exeName = if ($HasGui) { 'wpsrecorder.exe' } else { 'wpsrecorder_cli.exe' }
    [pscustomobject]@{
        Key       = $Key
        Root      = $RootName
        Suffix    = $Suffix
        HasGui    = $HasGui
        HasCli    = $HasCli
        Stage     = $stage
        ZipPath   = Join-Path $PackDir "$base-win64.zip"
        SetupPath = Join-Path $PackDir "$base-setup.exe"
        SetupName = "$base-setup.exe"
        Display   = $display
        ExeName   = $exeName
    }
}

$packages = New-Object System.Collections.Generic.List[object]
if ($Split) {
    $packages.Add((New-PackageDefinition -Key 'wpsrecorder' -RootName 'wpsrecorder' `
                -Suffix 'gui' -HasGui $true -HasCli $false))
    $packages.Add((New-PackageDefinition -Key 'wpsrecorder-cli' -RootName 'wpsrecorder-cli' `
                -Suffix 'cli' -HasGui $false -HasCli $true))
}
else {
    if ($WantGui -and $WantCli) {
        $packages.Add((New-PackageDefinition -Key 'wpsrecorder' -RootName 'wpsrecorder' `
                    -Suffix '' -HasGui $true -HasCli $true))
    }
    elseif ($WantGui) {
        # 只打 GUI 时也必须带 -gui- 后缀：不带就会与合包同名（wpsrecorder-<版本>-win64.zip），
        # 两个包互相覆盖，而文件名看不出内容少了 CLI（README §10 的产物表也按 -gui- 命名）。
        $packages.Add((New-PackageDefinition -Key 'wpsrecorder' -RootName 'wpsrecorder' `
                    -Suffix 'gui' -HasGui $true -HasCli $false))
    }
    else {
        $packages.Add((New-PackageDefinition -Key 'wpsrecorder-cli' -RootName 'wpsrecorder-cli' `
                    -Suffix 'cli' -HasGui $false -HasCli $true))
    }
}

# ── 3. 逐包暂存 ──────────────────────────────────────────────────────
Write-Step '[3/6] 组装 stage'
$ffmpegDlls = @('avcodec-62.dll', 'avformat-62.dll', 'avfilter-11.dll', 'avutil-60.dll', 'swscale-9.dll', 'swresample-6.dll')
$vcRuntime = @('vcruntime140.dll', 'vcruntime140_1.dll', 'msvcp140.dll', 'msvcp140_1.dll',
    'msvcp140_2.dll', 'msvcp140_atomic_wait.dll', 'msvcp140_codecvt_ids.dll')

function Add-RuntimeFiles {
    param([string]$TargetDir)
    foreach ($dll in $ffmpegDlls) {
        $src = Join-Path $FfmpegBin $dll
        if (-not (Test-Path $src)) { Write-Fail "缺少 FFmpeg 运行库：$src" }
        Copy-Item $src (Join-Path $TargetDir $dll) -Force
    }
    $vcRedist = Join-Path $TargetDir 'vc_redist.x64.exe'
    if (Test-Path $vcRedist) { Remove-Item $vcRedist -Force }
    foreach ($dll in $vcRuntime) {
        $src = Join-Path $env:SystemRoot ('System32\' + $dll)
        if (Test-Path $src) { Copy-Item $src (Join-Path $TargetDir $dll) -Force }
    }
    if (-not (Test-Path (Join-Path $TargetDir 'vcruntime140.dll'))) {
        Write-Fail '没有拿到 vcruntime140.dll，目标机可能缺 VC++ 运行时'
    }
}

function New-PackageStage {
    param($Pkg)
    if (Test-Path $Pkg.Stage) { Remove-Item $Pkg.Stage -Recurse -Force }
    New-Item -ItemType Directory -Path $Pkg.Stage -Force | Out-Null

    if ($Pkg.HasGui) {
        Copy-Item $BuiltGui.FullName (Join-Path $Pkg.Stage 'wpsrecorder.exe') -Force
        Invoke-Checked "windeployqt（$($Pkg.Key)）" {
            & $Windep --release --no-translations --compiler-runtime --dir "$($Pkg.Stage)" `
                (Join-Path $Pkg.Stage 'wpsrecorder.exe') | Out-Host
            if ($LASTEXITCODE -ne 0) { throw "windeployqt 退出码 $LASTEXITCODE" }
        }
    }
    if ($Pkg.HasCli) {
        Copy-Item $BuiltCli.FullName (Join-Path $Pkg.Stage 'wpsrecorder_cli.exe') -Force
    }

    Add-RuntimeFiles $Pkg.Stage

    $readme = Join-Path $Pkg.Stage 'README.txt'
    $lines = New-Object System.Collections.Generic.List[string]
    $lines.Add("wpsrecorder $Version - Windows 桌面录屏")
    $lines.Add('==================================================')
    $lines.Add('')
    $lines.Add('运行环境：Windows 10 1903 及以上（WGC 抓屏要求）；不需要装 Qt、FFmpeg 或 Visual Studio。')
    if ($Pkg.HasGui) {
        $lines.Add('免安装：解压到任意目录，双击 wpsrecorder.exe 即可（卸载 = 删掉这个目录）。')
    }
    else {
        $lines.Add('免安装：解压到任意目录，在命令行里运行 wpsrecorder_cli.exe --help。')
    }
    $lines.Add("安装版：运行 $($Pkg.SetupName)，装到当前用户的")
    $lines.Add("        %LOCALAPPDATA%\Programs\$($Pkg.Key)，控制面板/设置里会出现卸载项。")
    $lines.Add('')
    if ($Pkg.HasGui) {
        $lines.Add('图形界面（wpsrecorder.exe）')
        $lines.Add('  - 选目标（显示器 / 自定义区域 / 某个窗口）、帧率、分辨率、音源、容器，点“开始录制”。')
        $lines.Add('  - 录制时主窗口收起、右下角留一个悬浮条（计时 + 暂停 + 停止）。')
        $lines.Add('  - 从录制列表点击“剪辑”，在素材库导入视频或图片，将素材和效果拖到时间线。')
        $lines.Add('  - 剪辑导出支持 MP4、MKV 和 WebM，可导出整个时间线、区间或选中范围。')
        $lines.Add('  - 字幕烧录、语音识别与剪辑导出均在进程内完成，无需外部 ffmpeg.exe。')
        $lines.Add('  - 设置落在 %LOCALAPPDATA%\wpsrec\wpsrecorder\settings.ini，重启后仍然生效。')
        $lines.Add('')
    }
    if ($Pkg.HasCli) {
        $lines.Add('命令行（wpsrecorder_cli.exe）')
        $lines.Add('  wpsrecorder_cli.exe --record --output D:\rec\a.mp4 --fps 60 --res 1920x1080 --duration 10')
        $lines.Add('  wpsrecorder_cli.exe --status                      查看当前会话状态（单行 JSON）')
        $lines.Add('  wpsrecorder_cli.exe --stop                        停止正在进行的录制')
        $lines.Add('  wpsrecorder_cli.exe --recover --dir D:\rec        给上次异常退出留下的 .part 收尾')
        $lines.Add('  wpsrecorder_cli.exe --trim --input a.mp4 --begin 5 --end 20 --output b.mp4')
        $lines.Add('  wpsrecorder_cli.exe --split --input a.mp4 --at 30 --at 60 --out-dir parts')
        $lines.Add('  wpsrecorder_cli.exe --join --input p1.mp4 --input p2.mp4 --output c.mp4')
        $lines.Add('  wpsrecorder_cli.exe --version / --help            版本与全部参数')
        $lines.Add('')
        $lines.Add('  退出码：0 成功、1 内部错误、2 参数错误、3 环境不可用、4 已是录制中、5 文件已存在、130 被 Ctrl+C 中断。')
        $lines.Add('')
    }
    $lines.Add('性能：整屏 1080p60 录制时裁剪、缩放与 BGRA→NV12 都在 GPU 上完成（WGC 走')
    $lines.Add('ID3D11VideoProcessor），一台 18 逻辑核的机器上整机 CPU 约 1.5%。')
    [System.IO.File]::WriteAllText($readme, ($lines -join "`r`n"), (New-Object System.Text.UTF8Encoding($true)))

    $must = @('README.txt', 'avcodec-62.dll', 'avformat-62.dll', 'swscale-9.dll',
        'swresample-6.dll', 'avutil-60.dll', 'vcruntime140.dll')
    if ($Pkg.HasGui) {
        $must += @('wpsrecorder.exe', 'Qt6Core.dll', 'Qt6Widgets.dll', 'Qt6Multimedia.dll',
            'platforms\qwindows.dll')
    }
    if ($Pkg.HasCli) { $must += 'wpsrecorder_cli.exe' }
    foreach ($item in $must) {
        if (-not (Test-Path (Join-Path $Pkg.Stage $item))) {
            Write-Fail "stage\$($Pkg.Key) 缺少 $item"
        }
    }
    $files = Get-ChildItem -Path $Pkg.Stage -Recurse -File
    Write-Note ("{0}: {1} 个文件，{2:N1} MB" -f $Pkg.Key, $files.Count,
        (($files | Measure-Object Length -Sum).Sum / 1MB))
}

foreach ($pkg in $packages) { New-PackageStage $pkg }

# ── 4. 免安装压缩包 ──────────────────────────────────────────────────
Write-Step '[4/6] 生成免安装压缩包'
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem

function New-PackageZip {
    param($Pkg)
    if (Test-Path $Pkg.ZipPath) { Remove-Item $Pkg.ZipPath -Force }
    $zip = [System.IO.Compression.ZipFile]::Open($Pkg.ZipPath, [System.IO.Compression.ZipArchiveMode]::Create)
    try {
        foreach ($file in (Get-ChildItem -Path $Pkg.Stage -Recurse -File | Sort-Object FullName)) {
            $relative = $file.FullName.Substring($Pkg.Stage.Length + 1).Replace('\', '/')
            $entryName = $Pkg.Root + '/' + $relative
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
    $info = Get-Item $Pkg.ZipPath
    Write-Note ("{0}：{1:N1} MB" -f $info.Name, ($info.Length / 1MB))
}

foreach ($pkg in $packages) { New-PackageZip $pkg }

# ── 5. 安装包 ────────────────────────────────────────────────────────
Write-Step '[5/6] 生成安装包（NSIS）'
if (-not (Test-Path $NsiPath)) { Write-Fail "缺少 NSIS 脚本：$NsiPath" }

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

$nsiBytes = [System.IO.File]::ReadAllBytes($NsiPath)
if ($nsiBytes.Length -lt 3 -or $nsiBytes[0] -ne 0xEF -or $nsiBytes[1] -ne 0xBB -or $nsiBytes[2] -ne 0xBF) {
    Write-Note 'wpsrecorder.nsi 少了 UTF-8 BOM，已自动补上（否则 makensis 报 Bad text encoding）'
    [System.IO.File]::WriteAllBytes($NsiPath, ([byte[]](0xEF, 0xBB, 0xBF) + $nsiBytes))
}

function New-PackageInstaller {
    param($Pkg)
    if (Test-Path $Pkg.SetupPath) { Remove-Item $Pkg.SetupPath -Force }
    $hasGui = if ($Pkg.HasGui) { 1 } else { 0 }
    $hasCli = if ($Pkg.HasCli) { 1 } else { 0 }
    Invoke-Checked "makensis（$($Pkg.Key)）" {
        & $NsisPath /V2 "/DAPP_VERSION=$Version" "/DAPP_KEY=$($Pkg.Key)" `
            "/DAPP_EXE=$($Pkg.ExeName)" "/DAPP_ICON_EXE=$($Pkg.ExeName)" `
            "/DAPP_HAS_GUI=$hasGui" "/DAPP_HAS_CLI=$hasCli" `
            "/DSOURCE_DIR=$($Pkg.Stage)" "/DOUT_FILE=$($Pkg.SetupPath)" `
            "/DASSET_DIR=$AssetDir" $NsiPath | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "makensis 退出码 $LASTEXITCODE" }
    }
    if (-not (Test-Path $Pkg.SetupPath)) { Write-Fail "安装包没生成：$($Pkg.SetupPath)" }
    $info = Get-Item $Pkg.SetupPath
    Write-Note ("{0}：{1:N1} MB" -f $info.Name, ($info.Length / 1MB))
}

foreach ($pkg in $packages) { New-PackageInstaller $pkg }

# ── 6. 逐包验证 ──────────────────────────────────────────────────────
Write-Step '[6/6] 验证（解压能跑 + 安装能跑）'
$savedPath = $env:PATH
$savedTemp = $env:TEMP
try {
    $env:PATH = "$env:SystemRoot\system32;$env:SystemRoot"
    if (Test-Path $SmokeDir) { Remove-Item $SmokeDir -Recurse -Force }
    New-Item -ItemType Directory -Path $SmokeDir -Force | Out-Null
    $env:TEMP = $SmokeDir
    $env:TMP = $SmokeDir

    function Test-Binary {
        param([string]$Dir, $Pkg)
        if ($Pkg.HasCli) {
            $cli = Join-Path $Dir 'wpsrecorder_cli.exe'
            if (-not (Test-Path $cli)) { Write-Fail "缺少 $cli" }
            $v = & $cli --version 2>&1
            if ($LASTEXITCODE -ne 0) { Write-Fail "cli 跑不起来：$v" }
            Write-Note ("cli --version: " + ($v -join ' '))
        }
        if ($Pkg.HasGui) {
            $gui = Join-Path $Dir 'wpsrecorder.exe'
            if (-not (Test-Path $gui)) { Write-Fail "缺少 $gui" }
            # 程序是单实例的：已有 wpsrecorder 在托盘/桌面上运行时，冒烟测试启动的新进程
            # 会立刻以退出码 0 退出，看起来像“缺 DLL”。先给出准确的原因。
            $running = @(Get-Process -Name 'wpsrecorder' -ErrorAction SilentlyContinue)
            if ($running.Count -gt 0) {
                $pids = ($running | ForEach-Object { $_.Id }) -join ', '
                Write-Fail "检测到已有 wpsrecorder 正在运行（PID $pids）；请先从托盘退出它，再重新打包验证（单实例机制会让新启动的冒烟进程立刻退出）"
            }
            $proc = Start-Process -FilePath $gui -WorkingDirectory $Dir -PassThru
            Start-Sleep -Seconds 5
            if ($proc.HasExited) { Write-Fail "GUI 启动后立刻退出（退出码 $($proc.ExitCode)），大概率缺 DLL" }
            Write-Note 'GUI 启动正常（进程存活 5 s）'
            Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
            Start-Sleep -Milliseconds 500
        }
    }

    foreach ($pkg in $packages) {
        $zipVerify = Join-Path $ZipVerifyDir $pkg.Key
        if (Test-Path $zipVerify) { Remove-Item $zipVerify -Recurse -Force }
        [System.IO.Compression.ZipFile]::ExtractToDirectory($pkg.ZipPath, $zipVerify)
        $entries = [System.IO.Compression.ZipFile]::OpenRead($pkg.ZipPath)
        try {
            $top = $entries.Entries | ForEach-Object { ($_.FullName -split '/')[0] } | Sort-Object -Unique
            if (($top -join ',') -ne $pkg.Root) {
                Write-Fail "zip 顶层应为 $($pkg.Root)，实际：$($top -join ', ')"
            }
            $bad = $entries.Entries | Where-Object { $_.FullName.Contains('\') } | Select-Object -First 1
            if ($bad) { Write-Fail "zip 里有反斜杠路径：$($bad.FullName)" }
            Write-Note ("zip 结构 OK：{0}，共 {1} 个条目" -f $pkg.Root, $entries.Entries.Count)
        }
        finally { $entries.Dispose() }

        $unpacked = Join-Path $zipVerify $pkg.Root
        Test-Binary -Dir $unpacked -Pkg $pkg

        if ($pkg.HasCli) {
            Push-Location $unpacked
            try {
                $smokeOut = Join-Path $SmokeDir ("unzip-$($pkg.Key)-smoke.mp4")
                & (Join-Path $unpacked 'wpsrecorder_cli.exe') --record --fps 30 --res 1280x720 `
                    --duration 3 --output $smokeOut | Out-Host
                if ($LASTEXITCODE -ne 0) { Write-Fail "解压版录制失败，退出码 $LASTEXITCODE" }
                if (-not (Test-Path $smokeOut)) { Write-Fail '解压版没产出文件' }
                Write-Note ("解压版录制成功：{0:N0} KB" -f ((Get-Item $smokeOut).Length / 1KB))
            }
            finally { Pop-Location }
        }

        $installTarget = Join-Path $InstallVerifyDir $pkg.Key
        if (Test-Path $installTarget) { Remove-Item $installTarget -Recurse -Force }
        New-Item -ItemType Directory -Path $installTarget -Force | Out-Null
        $installer = Start-Process -FilePath $pkg.SetupPath `
            -ArgumentList @('/S', "/D=$installTarget") -Wait -PassThru
        if ($installer.ExitCode -ne 0) { Write-Fail "安装包静默安装失败，退出码 $($installer.ExitCode)" }
        Test-Binary -Dir $installTarget -Pkg $pkg

        $uninstaller = Join-Path $installTarget 'uninstall.exe'
        if (-not (Test-Path $uninstaller)) { Write-Fail '安装目录里没有 uninstall.exe' }
        $un = Start-Process -FilePath $uninstaller -ArgumentList @('/S') -Wait -PassThru
        if ($un.ExitCode -ne 0) { Write-Fail "静默卸载失败，退出码 $($un.ExitCode)" }
        Start-Sleep -Milliseconds 800
        if (Test-Path (Join-Path $installTarget $pkg.ExeName)) {
            Write-Fail "卸载后 $($pkg.ExeName) 还在"
        }
        Write-Note ("$($pkg.Key) 静默卸载 OK")
    }
}
finally {
    $env:PATH = $savedPath
    $env:TEMP = $savedTemp
    $env:TMP = $savedTemp
}

# ── 清单 ─────────────────────────────────────────────────────────────
$manifestLines = New-Object System.Collections.Generic.List[string]
$manifestLines.Add('wpsrecorder 分发包清单')
$manifestLines.Add('======================')
$manifestLines.Add(('生成时间：{0:yyyy-MM-dd HH:mm:ss}' -f (Get-Date)))
$manifestLines.Add('生成方式：scripts\package.ps1')
$manifestLines.Add("版本    ：$Version")
$manifestLines.Add("布局    ：$LayoutName；组件：$Components")
$manifestLines.Add('')
foreach ($pkg in $packages) {
    $files = Get-ChildItem $pkg.Stage -Recurse -File | Sort-Object FullName
    $manifestLines.Add("── $($pkg.Key) ──────────────────────────────────────")
    $manifestLines.Add(('免安装包：{0}' -f (Split-Path -Leaf $pkg.ZipPath)))
    $manifestLines.Add(('安装包  ：{0}' -f (Split-Path -Leaf $pkg.SetupPath)))
    $manifestLines.Add(('文件数  ：{0}；目录顶层：{1}\' -f $files.Count, $pkg.Root))
    foreach ($file in $files) {
        $rel = $file.FullName.Substring($pkg.Stage.Length + 1)
        $hash = (Get-FileHash $file.FullName -Algorithm SHA256).Hash
        $manifestLines.Add(('  {0,-40} {1,10:N0} B  {2}' -f $rel, $file.Length, $hash))
    }
    $manifestLines.Add('')
}
$manifestLines.Add('验证结论：')
$manifestLines.Add('  1. 每个 zip 的条目路径全是正斜杠，顶层目录正确')
$manifestLines.Add('  2. 有 CLI 的包：解压后 --version 正常，真录 3 秒出片')
$manifestLines.Add('  3. 有 GUI 的包：解压后 GUI 进程存活 5 秒')
$manifestLines.Add('  4. 每个安装包 /S 静默安装到指定目录，程序能起来')
$manifestLines.Add('  5. uninstall.exe /S 能把装好的主程序删掉')
[System.IO.File]::WriteAllText($ManifestPath, ($manifestLines -join "`r`n"),
    (New-Object System.Text.UTF8Encoding($true)))
$script:Lines | Set-Content -Path $LogPath -Encoding UTF8

$elapsed = (Get-Date) - $script:StepStart
Write-Step '完成'
foreach ($pkg in $packages) {
    Write-Note ("免安装包：{0}" -f $pkg.ZipPath)
    Write-Note ("安装包  ：{0}" -f $pkg.SetupPath)
}
Write-Note "清    单：$ManifestPath"
Write-Note "日    志：$LogPath"
Write-Note ("总用时：{0:N1} 分钟" -f $elapsed.TotalMinutes)
exit 0
