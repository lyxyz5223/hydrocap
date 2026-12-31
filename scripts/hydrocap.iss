; hydrocap 安装包脚本（Inno Setup 7 / Unicode）
;
; 由 scripts\package.ps1 调用。编译时通过 ISCC --define 传入：
;   APP_VERSION  版本号，用于显示名与版本资源
;   APP_KEY      安装标识（合包 / GUI 包为 hydrocap，纯 CLI 包为 hydrocap-cli）
;   APP_DISPLAY  显示名
;   APP_EXE      主程序文件名（有 GUI 时是 hydrocap.exe，纯 CLI 时是 hydrocap_cli.exe）
;   APP_HAS_GUI  1 表示包含图形界面
;   SOURCE_DIR   该包 stage 目录的绝对路径（要打进安装包的文件集合）
;   ASSET_DIR    安装包资源目录（hydrocap.ico、welcome.bmp）
;   OUT_DIR      安装包输出目录
;   OUT_BASE     安装包输出文件名（不含 .exe）
;
; 安装器以管理员权限运行：PrivilegesRequired=admin 会在启动时自动请求 UAC，
; 并以管理员安装模式运行（快捷方式与卸载项写到所有用户位置，默认目录 {autopf}）。
;
; 手工编译示例：
;   ISCC --define=APP_VERSION=0.1.0 --define=SOURCE_DIR=... --define=OUT_DIR=... --define=OUT_BASE=... hydrocap.iss

#ifndef APP_VERSION
  #define APP_VERSION "0.0.0"
#endif
#ifndef APP_KEY
  #define APP_KEY "hydrocap"
#endif
#ifndef APP_HAS_GUI
  #define APP_HAS_GUI 1
#endif
#ifndef APP_DISPLAY
  #if APP_HAS_GUI
    #define APP_DISPLAY "hydrocap 屏幕录制"
  #else
    #define APP_DISPLAY "hydrocap 命令行"
  #endif
#endif
#ifndef APP_EXE
  #if APP_HAS_GUI
    #define APP_EXE "hydrocap.exe"
  #else
    #define APP_EXE "hydrocap_cli.exe"
  #endif
#endif
#ifndef OUT_DIR
  #define OUT_DIR "."
#endif
#ifndef OUT_BASE
  #define OUT_BASE "hydrocap-setup"
#endif

[Setup]
AppId={#APP_KEY}
AppName={#APP_DISPLAY}
AppVersion={#APP_VERSION}
AppVerName={#APP_DISPLAY} {#APP_VERSION}
AppPublisher=hydrocap
AppPublisherURL=https://github.com/lyxyz5223/hydrocap
AppSupportURL=https://github.com/lyxyz5223/hydrocap
DefaultDirName={autopf}\{#APP_KEY}
DefaultGroupName={#APP_DISPLAY}
DisableProgramGroupPage=yes
DisableWelcomePage=no
WizardStyle=modern
WizardImageFile={#ASSET_DIR}\welcome.bmp
SetupIconFile={#ASSET_DIR}\hydrocap.ico
UninstallDisplayIcon={app}\{#APP_EXE}
Compression=lzma2/max
SolidCompression=yes
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
CloseApplications=no
RestartApplications=no
SetupLogging=yes
UninstallLogging=yes
VersionInfoVersion={#APP_VERSION}.0
VersionInfoTextVersion={#APP_VERSION}
VersionInfoProductVersion={#APP_VERSION}.0
VersionInfoProductTextVersion={#APP_VERSION}
VersionInfoProductName={#APP_DISPLAY}
VersionInfoDescription={#APP_DISPLAY} {#APP_VERSION} 安装程序
VersionInfoCompany=hydrocap
VersionInfoCopyright=本机自用构建，未附带第三方许可文件
OutputDir={#OUT_DIR}
OutputBaseFilename={#OUT_BASE}

[Languages]
Name: "chinesesimplified"; MessagesFile: "compiler:Languages\ChineseSimplified.isl"

[Messages]
WelcomeLabel1=欢迎安装 {#APP_DISPLAY} {#APP_VERSION}
WelcomeLabel2=点击「下一步」继续。
FinishedHeadingLabel=安装完成
FinishedLabel={#APP_DISPLAY} {#APP_VERSION} 已安装完成。

[Tasks]
#if APP_HAS_GUI
Name: "desktopicon"; Description: "桌面快捷方式"; GroupDescription: "附加任务："; Flags: checkedonce
Name: "startmenuicon"; Description: "开始菜单快捷方式"; GroupDescription: "附加任务："; Flags: checkedonce
#endif

[Files]
Source: "{#SOURCE_DIR}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
#if APP_HAS_GUI
Name: "{group}\{#APP_DISPLAY}"; Filename: "{app}\{#APP_EXE}"; WorkingDir: "{app}"; Tasks: startmenuicon
Name: "{group}\卸载 {#APP_DISPLAY}"; Filename: "{uninstallexe}"; Tasks: startmenuicon
Name: "{autodesktop}\{#APP_DISPLAY}"; Filename: "{app}\{#APP_EXE}"; WorkingDir: "{app}"; Tasks: desktopicon
#endif

[Run]
#if APP_HAS_GUI
Filename: "{app}\{#APP_EXE}"; Description: "启动 {#APP_DISPLAY}"; Flags: nowait postinstall skipifsilent
#endif

[Code]
const
  { 与 src/ipc/hydrocaplisessionlock.h 中的 GUI 和录制会话互斥锁保持一致。 }
  HydrocapMutexes = 'Local\hydrocap.gui,Local\hydrocap.session';
  HydrocapRunningMessage =
    'Hydrocap 正在运行。' + #13#10 +
    '如在录制，请先停止并等待保存完成，再从托盘菜单选择「退出」。' + #13#10 +
    '如在使用命令行录制，请先停止该录制任务。';

function WaitForHydrocapExit(SilentMode: Boolean): Boolean;
begin
  Result := False;
  while CheckForMutexes(HydrocapMutexes) do
  begin
    Log(HydrocapRunningMessage);
    if SilentMode then
      Exit;
    if MsgBox(HydrocapRunningMessage + #13#10 + '完全退出后，点击「重试」。',
      mbInformation, MB_RETRYCANCEL) <> IDRETRY then
      Exit;
  end;
  Result := True;
end;

function InitializeSetup: Boolean;
begin
  Result := WaitForHydrocapExit(WizardSilent);
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  Result := '';
  if CheckForMutexes(HydrocapMutexes) then
  begin
    Log(HydrocapRunningMessage);
    Result := HydrocapRunningMessage;
  end;
end;

function InitializeUninstall: Boolean;
begin
  Result := WaitForHydrocapExit(UninstallSilent);
end;
