<#
.SYNOPSIS
    把 hydrocap 打成分发形态：免安装压缩包 + 安装包。

.DESCRIPTION
    支持按“布局”和“组件”两个维度打包：

      -Layout together   GUI 与 CLI 放在同一个 zip / 同一个安装包里（默认）
      -Layout separate   GUI 与 CLI 各自一个 zip、各自一个安装包
      -Components both   同时打 GUI 与 CLI（默认）
      -Components gui    只打 hydrocap.exe
      -Components cli    只打 hydrocap_cli.exe

    默认等价于：-Layout together -Components both。

    GUI 不依赖 CLI（CMake 只链接 runtime/ipc/codec，不链接 hydrocap::cli），
    所以只打 GUI 时不需要把 hydrocap_cli.exe 放进包里。

    产物落在 pack\：

        hydrocap-<版本>-win64.zip             合包免安装
        hydrocap-<版本>-setup.exe             合包安装包
        hydrocap-gui-<版本>-win64.zip         分包：仅 GUI
        hydrocap-cli-<版本>-win64.zip         分包：仅 CLI

    中间物都在 pack\work\：build、stage\<包名>、assets。脚本自身在
    scripts\，不混进 pack\。

    脚本只负责构建与打包，不启动产物，也不执行安装或卸载验证。

.PARAMETER Version
    版本号，写进文件名与安装包的显示名。不给时优先从 CLI 的 --version 读，
    没有 CLI 时从 CMakeLists.txt 的 project(VERSION) 读。

.PARAMETER SkipBuild
    跳过配置与构建，直接用 pack\work\build 里已有的 Release 产物。

.PARAMETER Reconfigure
    强制重新跑一遍 cmake 配置。

.PARAMETER QtRoot / FfmpegRoot / CMake / VsPath / IsccPath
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
    [string]$IsccPath = ''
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
$LogPath = Join-Path $PackDir 'package.log'
$ManifestPath = Join-Path $PackDir 'MANIFEST.txt'
$IssPath = Join-Path $ScriptDir 'hydrocap.iss'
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
Write-Step '[1/6] 解析工具链'
Write-Note ("打包布局：{0}；组件：{1}" -f $LayoutName, $Components)

$minimumIsccVersion = [version]'7.1.1'
if (-not $IsccPath) {
    $found = Get-Command ISCC.exe -ErrorAction SilentlyContinue
    if ($found) { $IsccPath = $found.Source }
}
if (-not $IsccPath) {
    $candidates = @(
        (Join-Path ${env:ProgramFiles(x86)} 'Inno Setup 7\ISCC.exe'),
        (Join-Path $env:ProgramFiles 'Inno Setup 7\ISCC.exe')
    )
    $hit = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
    if ($hit) { $IsccPath = $hit }
}
if (-not $IsccPath -or -not (Test-Path -LiteralPath $IsccPath -PathType Leaf)) {
    Write-Fail "找不到 ISCC.exe。请安装 Inno Setup $minimumIsccVersion 或更高版本，或用 -IsccPath 指定"
}
$isccVersionExitCode = 1
try {
    $isccVersionText = (& $IsccPath --version 2>$null | Out-String).Trim()
    $isccVersionExitCode = $LASTEXITCODE
}
catch {
    $isccVersionText = ''
}
$isccVersion = $null
if ($isccVersionExitCode -ne 0 -or -not [version]::TryParse($isccVersionText, [ref]$isccVersion)) {
    Write-Fail "无法从 $IsccPath 读取 Inno Setup 编译器版本。需要 $minimumIsccVersion 或更高版本"
}
if ($isccVersion -lt $minimumIsccVersion) {
    Write-Fail "检测到 Inno Setup $isccVersion。需要 $minimumIsccVersion 或更高版本"
}
Write-Note "Inno Setup ${isccVersion}: $IsccPath"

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
    if ($env:HYDROCAP_QT_ROOT) { $QtRoot = $env:HYDROCAP_QT_ROOT } else { $QtRoot = 'D:\Qt\6.7.2\msvc2019_64' }
}
$Windep = Join-Path $QtRoot 'bin\windeployqt.exe'
if ($WantGui -and -not (Test-Path $Windep)) {
    Write-Fail "找不到 windeployqt：$Windep（用 -QtRoot 指定 Qt 安装根）"
}
if ($WantGui) { Write-Note "Qt: $QtRoot" }

if (-not $FfmpegRoot) {
    if ($env:HYDROCAP_FFMPEG_ROOT) { $FfmpegRoot = $env:HYDROCAP_FFMPEG_ROOT } else { $FfmpegRoot = 'E:\C++\Libraries\ffmpeg-shared' }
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
$StampFile = Join-Path $BuildDir 'hydrocap-package.cfg'
$guiFlag = if ($WantGui) { 'ON' } else { 'OFF' }
$wantStamp = 'Release' + "`nGUI=$guiFlag" + "`nQt=$QtRoot" + "`nFFmpeg=$FfmpegRoot"
$configureArgs = @(
    '-S', $Root, '-B', $BuildDir, '-G', 'Ninja',
    '-DCMAKE_BUILD_TYPE=Release',
    '-DHYDROCAP_BUILD_TESTS=OFF',
    '-DHYDROCAP_BUILD_TOOLS=OFF',
    "-DHYDROCAP_BUILD_GUI=$guiFlag",
    '-DHYDROCAP_WITH_FFMPEG=ON',
    "-DHYDROCAP_FFMPEG_ROOT=$FfmpegRoot"
)
# 只打 CLI 时不传 Qt 根：src/gui 根本不参与配置，Qt 也就不是构建前提。
if ($WantGui) { $configureArgs += "-DHYDROCAP_QT_ROOT=$QtRoot" }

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
    Write-Step '[2/6] 配置 pack/build（Release）'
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
    Write-Step '[2/6] 配置已存在，增量刷新'
    # 不能只靠 ninja 的“Re-running CMake”：新增目标/规则时，ninja 在本次调用里
    # 重新生成 build.ninja 后仍会报 unknown build rule（例如新加的 hydrocap_media）。
    # 先显式配置一遍，把 build.ninja 和 CMakeFiles/rules.ninja 都刷新好再构建。
    Invoke-Checked 'cmake configure' {
        & $CMake @configureArgs | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "cmake 退出码 $LASTEXITCODE" }
    }
}

# ── 2. 构建 ──────────────────────────────────────────────────────────
$targets = @()
if ($WantGui) { $targets += 'hydrocap' }
if ($WantCli) { $targets += 'hydrocap_cli' }
$targetText = $targets -join ' + '
Write-Step "[3/6] 构建 $targetText"
if (-not $SkipBuild) {
    Invoke-Checked 'cmake --build' {
        & $CMake --build $BuildDir --config Release --target $targets --parallel | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "构建失败，退出码 $LASTEXITCODE" }
    }
}

$BuiltGui = $null
$BuiltCli = $null
if ($WantGui) {
    $BuiltGui = Get-ChildItem -Path $BuildDir -Recurse -Filter 'hydrocap.exe' |
        Where-Object { $_.FullName -notmatch '\\(tests|tools)\\' } | Select-Object -First 1
    if (-not $BuiltGui) { Write-Fail "pack/build 里没有 hydrocap.exe（先跑一次不带 -SkipBuild 的）" }
    Write-Note ("gui: {0} ({1:N1} KB)" -f $BuiltGui.FullName, ($BuiltGui.Length / 1KB))
}
if ($WantCli) {
    $BuiltCli = Get-ChildItem -Path $BuildDir -Recurse -Filter 'hydrocap_cli.exe' | Select-Object -First 1
    if (-not $BuiltCli) { Write-Fail "pack/build 里没有 hydrocap_cli.exe（先跑一次不带 -SkipBuild 的）" }
    Write-Note ("cli: {0} ({1:N1} KB)" -f $BuiltCli.FullName, ($BuiltCli.Length / 1KB))
}

if (-not $Version) {
    if ($BuiltCli) {
        $probe = & $BuiltCli.FullName --version 2>&1
        if ($probe -match 'hydrocap\s+(\d+\.\d+\.\d+)') { $Version = $Matches[1] }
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
# 版本号要进文件名（hydrocap-<版本>-win64.zip）、ISCC 的 --define 和安装包的
# VersionInfoVersion（它要求恰好四段数字）。显式传参写错（"1.0"、"1.0.0 beta"、"v1.0.0"）
# 时，错误会拖到第 6/6 步的 ISCC 才爆，前面几分钟的构建全白做——所以在这里就拦住。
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
    $base = if ($Suffix) { "hydrocap-$Suffix-$Version" } else { "hydrocap-$Version" }
    $stage = Join-Path $StageDir $Key
    # Windows PowerShell 5.1 不允许在哈希表字面量里直接写 if 语句作为值，先算出来。
    $display = if ($HasGui) { 'hydrocap 屏幕录制' } else { 'hydrocap 命令行' }
    $exeName = if ($HasGui) { 'hydrocap.exe' } else { 'hydrocap_cli.exe' }
    [pscustomobject]@{
        Key       = $Key
        Root      = $RootName
        Suffix    = $Suffix
        HasGui    = $HasGui
        HasCli    = $HasCli
        Stage     = $stage
        ZipPath   = Join-Path $PackDir "$base-win64.zip"
        SetupPath = Join-Path $PackDir "$base-setup.exe"
        Display   = $display
        ExeName   = $exeName
    }
}

$packages = New-Object System.Collections.Generic.List[object]
if ($Split) {
    $packages.Add((New-PackageDefinition -Key 'hydrocap' -RootName 'hydrocap' `
                -Suffix 'gui' -HasGui $true -HasCli $false))
    $packages.Add((New-PackageDefinition -Key 'hydrocap-cli' -RootName 'hydrocap-cli' `
                -Suffix 'cli' -HasGui $false -HasCli $true))
}
else {
    if ($WantGui -and $WantCli) {
        $packages.Add((New-PackageDefinition -Key 'hydrocap' -RootName 'hydrocap' `
                    -Suffix '' -HasGui $true -HasCli $true))
    }
    elseif ($WantGui) {
        # 只打 GUI 时也必须带 -gui- 后缀：不带就会与合包同名（hydrocap-<版本>-win64.zip），
        # 两个包互相覆盖，而文件名看不出内容少了 CLI（README §10 的产物表也按 -gui- 命名）。
        $packages.Add((New-PackageDefinition -Key 'hydrocap' -RootName 'hydrocap' `
                    -Suffix 'gui' -HasGui $true -HasCli $false))
    }
    else {
        $packages.Add((New-PackageDefinition -Key 'hydrocap-cli' -RootName 'hydrocap-cli' `
                    -Suffix 'cli' -HasGui $false -HasCli $true))
    }
}

# ── 3. 逐包暂存 ──────────────────────────────────────────────────────
Write-Step '[4/6] 组装 stage'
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
        Copy-Item $BuiltGui.FullName (Join-Path $Pkg.Stage 'hydrocap.exe') -Force
        Invoke-Checked "windeployqt（$($Pkg.Key)）" {
            & $Windep --release --no-translations --compiler-runtime --dir "$($Pkg.Stage)" `
                (Join-Path $Pkg.Stage 'hydrocap.exe') | Out-Host
            if ($LASTEXITCODE -ne 0) { throw "windeployqt 退出码 $LASTEXITCODE" }
        }
    }
    if ($Pkg.HasCli) {
        Copy-Item $BuiltCli.FullName (Join-Path $Pkg.Stage 'hydrocap_cli.exe') -Force
    }

    Add-RuntimeFiles $Pkg.Stage

    $must = @('avcodec-62.dll', 'avformat-62.dll', 'swscale-9.dll',
        'swresample-6.dll', 'avutil-60.dll', 'vcruntime140.dll')
    if ($Pkg.HasGui) {
        $must += @('hydrocap.exe', 'Qt6Core.dll', 'Qt6Widgets.dll', 'Qt6Multimedia.dll',
            'platforms\qwindows.dll')
    }
    if ($Pkg.HasCli) { $must += 'hydrocap_cli.exe' }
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
Write-Step '[5/6] 生成免安装压缩包'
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
Write-Step '[6/6] 生成安装包（Inno Setup）'
if (-not (Test-Path $IssPath)) { Write-Fail "缺少 Inno Setup 脚本：$IssPath" }

$assetsMissing = @(@('welcome.bmp', 'hydrocap.ico') | Where-Object { -not (Test-Path (Join-Path $AssetDir $_)) })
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
foreach ($asset in 'welcome.bmp', 'hydrocap.ico') {
    if (-not (Test-Path (Join-Path $AssetDir $asset))) {
        Write-Fail ("安装包资源仍然缺失：{0}" -f (Join-Path $AssetDir $asset))
    }
}

$issBytes = [System.IO.File]::ReadAllBytes($IssPath)
if ($issBytes.Length -lt 3 -or $issBytes[0] -ne 0xEF -or $issBytes[1] -ne 0xBB -or $issBytes[2] -ne 0xBF) {
    Write-Note 'hydrocap.iss 少了 UTF-8 BOM，已自动补上'
    [System.IO.File]::WriteAllBytes($IssPath, ([byte[]](0xEF, 0xBB, 0xBF) + $issBytes))
}

function New-PackageInstaller {
    param($Pkg)
    if (Test-Path $Pkg.SetupPath) { Remove-Item $Pkg.SetupPath -Force }
    $hasGui = if ($Pkg.HasGui) { 1 } else { 0 }
    $outDir = Split-Path -Parent $Pkg.SetupPath
    $outBase = [System.IO.Path]::GetFileNameWithoutExtension($Pkg.SetupPath)
    Invoke-Checked "ISCC（$($Pkg.Key)）" {
        & $IsccPath "--define=APP_VERSION=$Version" "--define=APP_KEY=$($Pkg.Key)" `
            "--define=APP_DISPLAY=$($Pkg.Display)" "--define=APP_EXE=$($Pkg.ExeName)" `
            "--define=APP_HAS_GUI=$hasGui" "--define=SOURCE_DIR=$($Pkg.Stage)" `
            "--define=ASSET_DIR=$AssetDir" "--define=OUT_DIR=$outDir" `
            "--define=OUT_BASE=$outBase" $IssPath | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "ISCC 退出码 $LASTEXITCODE" }
    }
    if (-not (Test-Path $Pkg.SetupPath)) { Write-Fail "安装包没生成：$($Pkg.SetupPath)" }
    $info = Get-Item $Pkg.SetupPath
    Write-Note ("{0}：{1:N1} MB" -f $info.Name, ($info.Length / 1MB))
}

foreach ($pkg in $packages) { New-PackageInstaller $pkg }

# ── 清单 ─────────────────────────────────────────────────────────────
$manifestLines = New-Object System.Collections.Generic.List[string]
$manifestLines.Add('hydrocap 分发包清单')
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
