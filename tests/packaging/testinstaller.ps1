[CmdletBinding()]
param(
    [string]$IsccPath = ''
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2.0

$repo = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
$testId = 'hydrocap-setup-test-' + [guid]::NewGuid().ToString('N')
$work = Join-Path $repo "pack/work/$testId"
$probeScripts = Join-Path $work 'version-probe/scripts'
$probePack = Join-Path $work 'version-probe/pack'
New-Item -ItemType Directory -Path $probeScripts, $probePack -Force | Out-Null
Write-Host "测试日志：$work"

# 在独立目录运行实际打包入口。即使版本校验失效，不存在的 CMake 路径也会拦住构建。
$packageScript = Join-Path $probeScripts 'package.ps1'
Copy-Item -LiteralPath (Join-Path $repo 'scripts/package.ps1') -Destination $packageScript
$missingCmake = Join-Path $work 'missing-cmake.exe'
$oldCompiler = Join-Path $work 'old-iscc.cmd'
$badCompiler = Join-Path $work 'invalid-iscc.cmd'
$minimumCompiler = Join-Path $work 'minimum-iscc.cmd'
Set-Content -LiteralPath $oldCompiler -Encoding Ascii -Value '@echo 7.1.0', '@exit /b 0'
Set-Content -LiteralPath $badCompiler -Encoding Ascii -Value '@echo invalid version', '@exit /b 1'
Set-Content -LiteralPath $minimumCompiler -Encoding Ascii -Value '@echo 7.1.1', '@exit /b 0'

foreach ($case in @(
    @{ Name = 'old'; Compiler = $oldCompiler; Expected = '检测到 Inno Setup 7.1.0。需要 7.1.1 或更高版本' }
    @{ Name = 'invalid'; Compiler = $badCompiler; Expected = '读取 Inno Setup 编译器版本。需要 7.1.1 或更高版本' }
    @{ Name = 'minimum'; Compiler = $minimumCompiler; Expected = "找不到 cmake：$missingCmake" }
)) {
    $stdout = Join-Path $work "version-$($case.Name).out.log"
    $stderr = Join-Path $work "version-$($case.Name).err.log"
    $arguments = "-NoProfile -ExecutionPolicy Bypass -File `"$packageScript`" -IsccPath `"$($case.Compiler)`" -VsPath `"$work`" -CMake `"$missingCmake`""
    $process = Start-Process -FilePath 'powershell.exe' -ArgumentList $arguments -Wait -PassThru -WindowStyle Hidden -RedirectStandardOutput $stdout -RedirectStandardError $stderr
    $caseLog = Join-Path $work "version-$($case.Name).log"
    Move-Item -LiteralPath (Join-Path $probePack 'package.log') -Destination $caseLog
    $output = Get-Content -LiteralPath $caseLog -Raw -Encoding UTF8
    if ($process.ExitCode -eq 0 -or -not $output -or -not $output.Contains($case.Expected)) {
        throw "编译器版本校验用例失败：$($case.Name)。日志：$caseLog"
    }
}
Write-Host '通过：旧版和无效版本在构建前被拒绝，最低版本进入后续工具链检查。'

if (-not $IsccPath) {
    Write-Host '跳过：未指定 -IsccPath，仅运行版本校验。'
    return
}
$IsccPath = (Resolve-Path -LiteralPath $IsccPath).Path
$installerScript = Join-Path $repo 'scripts/hydrocap.iss'
$installerSource = [IO.File]::ReadAllText($installerScript)
if ($installerSource -notmatch '(?m)^CloseApplications=no\s*$') {
    throw '安装器不得自动关闭 Hydrocap。'
}

$stage = Join-Path $work 'stage'
$target = Join-Path $work 'installed'
New-Item -ItemType Directory -Path $stage | Out-Null
Set-Content -LiteralPath (Join-Path $stage 'payload.txt') -Value 'installer regression fixture'
$payload = Join-Path $target 'payload.txt'
$setup = Join-Path $work 'fixture.exe'
$fixture = Join-Path $work 'fixture.iss'
$mutexPrefix = "Local\$testId."
$codeStart = $installerSource.IndexOf('[Code]')
if ($codeStart -lt 0) { throw '安装器缺少占用检查代码。' }

# 使用生产安装器的事件处理逻辑。测试应用只注册在 HKCU，文件只写入测试目录。
$fixtureSettings = @"
[Setup]
AppId=$testId
AppName=Hydrocap packaging fixture
AppVersion=1.0.0
DefaultDirName=$target
PrivilegesRequired=lowest
CloseApplications=no
OutputDir=$work
OutputBaseFilename=fixture

[Files]
Source: "$stage\payload.txt"; DestDir: "{app}"

"@
$fixtureCode = $installerSource.Substring($codeStart).Replace('Local\hydrocap.', $mutexPrefix)
[IO.File]::WriteAllText($fixture, $fixtureSettings + "`r`n" + $fixtureCode, [Text.UTF8Encoding]::new($true))
& $IsccPath /Q $fixture
if ($LASTEXITCODE -ne 0) { throw "编译测试安装器失败：$LASTEXITCODE" }

function Invoke-SilentInstaller {
    param([string]$File, [string]$CaseName)
    $log = Join-Path $work "$CaseName.log"
    $arguments = "/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /LOG=`"$log`""
    $process = Start-Process -FilePath $File -ArgumentList $arguments -PassThru -WindowStyle Hidden
    if (-not $process.WaitForExit(60000)) {
        # 静默逻辑回归时可能弹窗，结束本次启动的测试进程及其子进程。
        & "$env:SystemRoot\System32\taskkill.exe" /PID $process.Id /T /F | Out-Host
        throw "静默安装器测试超时：$CaseName。日志：$log"
    }
    $process.ExitCode
}

function Assert-BusyInstaller {
    param([string]$File, [string]$CaseName, [string]$Lock)
    $mutex = [Threading.Mutex]::new($false, ($mutexPrefix + $Lock))
    try {
        $code = Invoke-SilentInstaller $File $CaseName
        $log = Join-Path $work "$CaseName.log"
        if ($code -eq 0 -or -not (Select-String -LiteralPath $log -SimpleMatch 'Hydrocap 正在运行' -Quiet)) {
            throw "占用检测用例失败：$CaseName（退出码 $code）。日志：$log"
        }
    }
    finally {
        $mutex.Dispose()
    }
}

$uninstaller = Join-Path $target 'unins000.exe'
try {
    foreach ($lock in 'gui', 'session') {
        Assert-BusyInstaller $setup "setup-blocked-$lock" $lock
        if (Test-Path -LiteralPath $payload) { throw '应用运行期间写入了安装文件。' }
    }

    $code = Invoke-SilentInstaller $setup 'setup-clear'
    if ($code -ne 0 -or -not (Test-Path -LiteralPath $payload)) {
        throw "解除占用后的安装失败（退出码 $code）。日志：$work"
    }

    foreach ($lock in 'gui', 'session') {
        Assert-BusyInstaller $uninstaller "uninstall-blocked-$lock" $lock
        if (-not (Test-Path -LiteralPath $payload)) { throw '应用运行期间删除了安装文件。' }
    }
}
finally {
    if (Test-Path -LiteralPath $uninstaller) {
        $code = Invoke-SilentInstaller $uninstaller 'uninstall-clear'
        if ($code -ne 0 -or (Test-Path -LiteralPath $payload)) {
            throw "清理测试安装失败（退出码 $code）。日志：$work"
        }
    }
}
Write-Host '通过：GUI 和录制占用会拦截静默安装与卸载，退出后可以完成操作。'
