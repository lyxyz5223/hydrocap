; wpsrecorder 安装包脚本（NSIS 3.x / Unicode）
;
; 由 scripts\package.ps1 调用，编译时通过 /D 传入：
;   APP_VERSION  版本号，用于显示名与注册表
;   APP_KEY      注册表键与安装目录名（合包为 wpsrecorder，分包为 wpsrecorder / wpsrecorder-cli）
;   APP_DISPLAY  显示名
;   APP_EXE      主程序文件名（有 GUI 时是 wpsrecorder.exe，纯 CLI 时是 wpsrecorder_cli.exe）
;   APP_ICON_EXE 卸载项 DisplayIcon 指向的文件
;   APP_HAS_GUI  1 表示包含图形界面
;   APP_HAS_CLI  1 表示包含命令行
;   SOURCE_DIR   该包 stage 目录的绝对路径（要打进安装包的文件集合）
;   OUT_FILE     安装包输出路径
;
; 安装位置选 %LOCALAPPDATA%\Programs\<APP_KEY>（按用户安装），理由：
;   - 不需要管理员权限，双击就能装完，装完直接能录；装到 Program Files 会弹 UAC，
;     而且录屏这类工具本来也不需要管理员权限。
;   - 卸载/升级只动当前用户，删目录就干净（VS Code 的用户级安装也是这个路子）。
;
; 手工编译：makensis /DAPP_VERSION=0.1.0 /DSOURCE_DIR=... /DOUT_FILE=... wpsrecorder.nsi

Unicode true
!include "MUI2.nsh"
!include "nsDialogs.nsh"
!include "FileFunc.nsh"
!include "LogicLib.nsh"

!ifndef APP_VERSION
    !define APP_VERSION "0.0.0"
!endif
!ifndef SOURCE_DIR
    !error "SOURCE_DIR 未定义：用 /DSOURCE_DIR=<stage\app 的绝对路径> 传入"
!endif
!ifndef OUT_FILE
    !define OUT_FILE "wpsrecorder-${APP_VERSION}-setup.exe"
!endif

!ifndef APP_KEY
    !define APP_KEY "wpsrecorder"
!endif
!ifndef APP_HAS_GUI
    !define APP_HAS_GUI 1
!endif
!ifndef APP_HAS_CLI
    !define APP_HAS_CLI 1
!endif
!ifndef APP_DISPLAY
    !if ${APP_HAS_GUI} == 1
        !define APP_DISPLAY "wpsrecorder 屏幕录制"
    !else
        !define APP_DISPLAY "wpsrecorder 命令行"
    !endif
!endif
!ifndef APP_EXE
    !if ${APP_HAS_GUI} == 1
        !define APP_EXE "wpsrecorder.exe"
    !else
        !define APP_EXE "wpsrecorder_cli.exe"
    !endif
!endif
!ifndef APP_ICON_EXE
    !define APP_ICON_EXE "${APP_EXE}"
!endif

!define APP_NAME        "${APP_KEY}"
!define APP_PUBLISHER   "wpsrecorder"
!define UNINST_KEY      "Software\Microsoft\Windows\CurrentVersion\Uninstall\${APP_NAME}"

; 位图与图标由 pack\assets\make_assets.py 生成：welcome.bmp 按 2 倍像素画（164x314 的 2 倍），
; 显示时按原生像素落在 150% 缩放的屏幕上，不糊；wpsrecorder.ico 内含 16~256 七档尺寸，
; 窗口图标与快捷方式各取所需。package.ps1 传绝对路径；手工编译时在 pack\ 目录下运行 makensis 即可用相对路径。
!ifndef ASSET_DIR
    !define ASSET_DIR "assets"
!endif

Name "${APP_DISPLAY} ${APP_VERSION}"
BrandingText "${APP_DISPLAY} ${APP_VERSION}"
OutFile "${OUT_FILE}"
RequestExecutionLevel user
SetCompressor /SOLID lzma
SetCompressorDictSize 64

; 三件事决定了"好不好看"：
;   1. XPStyle：不写就是 Win95 那种灰底方块按钮，写了才用当前系统的视觉主题；
;   2. DPI 感知：这台机器是 2048x1280 逻辑分辨率跑在 3072x1920 面板上（150% 缩放），
;      不声明 DPI 感知时 Windows 会把整个安装窗口按 1.5 倍位图拉伸，字就糊了；
;   3. 位图与图标：不指定时 MUI2 用的是 NSIS 自带的老图（灰底小方块）。
XPStyle on
ManifestDPIAware true
ManifestDPIAwareness PerMonitorV2

!define MUI_ICON   "${ASSET_DIR}\wpsrecorder.ico"
!define MUI_UNICON "${ASSET_DIR}\wpsrecorder.ico"
!define MUI_WELCOMEFINISHPAGE_BITMAP "${ASSET_DIR}\welcome.bmp"
!define MUI_UNWELCOMEFINISHPAGE_BITMAP "${ASSET_DIR}\welcome.bmp"
!define MUI_BGCOLOR "F7F8FA"

; 文件属性里要能看到"这是什么、哪个版本"，否则资源管理器显示的是一个无名的 setup.exe。
VIProductVersion "${APP_VERSION}.0"
VIAddVersionKey /LANG=2052 "ProductName" "${APP_DISPLAY}"
VIAddVersionKey /LANG=2052 "FileDescription" "${APP_DISPLAY} ${APP_VERSION} 安装程序"
VIAddVersionKey /LANG=2052 "FileVersion" "${APP_VERSION}"
VIAddVersionKey /LANG=2052 "ProductVersion" "${APP_VERSION}"
VIAddVersionKey /LANG=2052 "CompanyName" "${APP_PUBLISHER}"
VIAddVersionKey /LANG=2052 "LegalCopyright" "本机自用构建，未附带第三方许可文件"

InstallDir "$LOCALAPPDATA\Programs\${APP_KEY}"
InstallDirRegKey HKCU "Software\${APP_NAME}" "InstallDir"
ShowInstDetails show

!define MUI_ABORTWARNING
!define MUI_WELCOMEPAGE_TITLE "欢迎安装 ${APP_DISPLAY} ${APP_VERSION}"
!define MUI_WELCOMEPAGE_TEXT "点击「下一步」继续。"
!define MUI_DIRECTORYPAGE_TEXT_TOP "选择安装位置，也可以直接输入其他目录。"
!define MUI_COMPONENTSPAGE_TEXT_TOP "取消勾选即可不安装对应项。"
; 不显示右侧"组件描述"面板：两个选项的名字已经说清了自己是干什么的，面板里只会留一行
; 提示语，反而把列表挤窄。
!define MUI_COMPONENTSPAGE_NODESC
!define MUI_FINISHPAGE_TITLE "安装完成"
!define MUI_FINISHPAGE_TEXT "${APP_DISPLAY} ${APP_VERSION} 已安装完成。"
!if ${APP_HAS_GUI} == 1
    !define MUI_FINISHPAGE_RUN "$INSTDIR\${APP_EXE}"
    !define MUI_FINISHPAGE_RUN_TEXT "启动 ${APP_DISPLAY}"
!endif
!define MUI_FINISHPAGE_SHOWREADME "$INSTDIR\README.txt"
!define MUI_FINISHPAGE_SHOWREADME_TEXT "查看说明文件"
!define MUI_FINISHPAGE_SHOWREADME_NOTCHECKED

!define MUI_PAGE_CUSTOMFUNCTION_SHOW PageUiFont
!insertmacro MUI_PAGE_WELCOME
!define MUI_PAGE_CUSTOMFUNCTION_SHOW PageUiFont
!insertmacro MUI_PAGE_DIRECTORY
; 只有带 GUI 的包才显示快捷方式组件页；纯 CLI 包没有桌面/开始菜单快捷方式。
!if ${APP_HAS_GUI} == 1
    !define MUI_PAGE_CUSTOMFUNCTION_SHOW PageUiFont
    !insertmacro MUI_PAGE_COMPONENTS
!endif
!define MUI_PAGE_CUSTOMFUNCTION_SHOW PageUiFont
!insertmacro MUI_PAGE_INSTFILES
!define MUI_PAGE_CUSTOMFUNCTION_SHOW PageUiFont
!insertmacro MUI_PAGE_FINISH

!define MUI_UNPAGE_CUSTOMFUNCTION_SHOW PageUiFont
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "SimpChinese"
!insertmacro MUI_LANGUAGE "English"

; MUI 的标题文字用的是语言串 $(^Font)，它默认是 "MS Shell Dlg"——中文 Windows 上会落到
; 一个不含汉字字形的西文字体，GDI 再逐字回退，于是出现"安 装  屏 幕 录 制"这种被撑散的间距。
; 覆盖成 Microsoft YaHei UI 之后，标题与正文字形才一致。
LangString ^Font ${LANG_SIMPCHINESE} "Microsoft YaHei UI"
LangString ^Font ${LANG_ENGLISH} "Segoe UI"

; ── 界面字体 ────────────────────────────────────────────────────────────
; 标题与正文是两条不同的路：MUI 的页眉标题用语言串 $(^Font)（上一段已覆盖），
; 而 nsDialogs 建出来的正文控件用的是对话框模板字体——它就是 "MS Shell Dlg"，
; 中文上落到一个不含汉字的西文字体，再由 GDI 逐字回退，于是汉字之间被插进半个字宽
; 的空隙，看着又糊又散（截图上就是"安 装  wpsrecorder  屏 幕 录 制"）。下面按系统 DPI
; 建两种字体，每页显示时直接发给 MUI 自己那几个控件（句柄就是 mui.* 全局变量）。
Var UiFont
Var UiTitleFont
Var UiFontMade

Function MakeUiFont
    ${If} $UiFontMade == 1
        Return
    ${EndIf}
    StrCpy $UiFontMade 1
    System::Call 'user32::GetDpiForSystem() i .r0'
    ${If} $0 < 96
        StrCpy $0 96
    ${EndIf}
    ; 字号换算：像素 = dpi * 点 / 72；lfHeight 取负数表示"字符高度"。
    ; 用 7pt / 10pt 而不是 MUI 默认的 9pt / 12pt：150% 缩放下窗口按 DLU 放大了，但 MUI
    ; 那几块文字框的像素高度没跟上（用的是模板里按 96dpi 算好的值），照搬 9pt 正文会
    ; 溢出到面板下沿、标题还会换行被裁。缩小一档后既放得下，也比未缩放时更清楚。
    IntOp $1 $0 * 7
    IntOp $1 $1 / 72
    IntOp $1 $1 * -1
    CreateFont $UiFont "Microsoft YaHei UI" "$1" "400"
    IntOp $2 $0 * 10
    IntOp $2 $2 / 72
    IntOp $2 $2 * -1
    CreateFont $UiTitleFont "Microsoft YaHei UI" "$2" "700"
FunctionEnd

; 每页显示时调用：把字体发给这一页的标题与正文控件。
; 只认 MUI 暴露出来的那几个句柄——不认识的页（例如安装进度页）就不动，避免把
; 进度条、日志框这类控件也一起换掉。WM_SETFONT = 0x0030。
Function PageUiFont
    Call MakeUiFont

    ${If} $mui.WelcomePage.Text != 0
        SendMessage $mui.WelcomePage.Title ${WM_SETFONT} $UiTitleFont 1
        SendMessage $mui.WelcomePage.Text ${WM_SETFONT} $UiFont 1
    ${EndIf}

    ${If} $mui.Header.SubText != 0
        SendMessage $mui.Header.SubText ${WM_SETFONT} $UiFont 1
    ${EndIf}

    ${If} $mui.DirectoryPage.Text != 0
        SendMessage $mui.DirectoryPage.Text ${WM_SETFONT} $UiFont 1
        SendMessage $mui.DirectoryPage.Directory 0x00B1 0 0
    ${EndIf}

    !if ${APP_HAS_GUI} == 1
    ${If} $mui.ComponentsPage.Text != 0
        SendMessage $mui.ComponentsPage.Text ${WM_SETFONT} $UiFont 1
        SendMessage $mui.ComponentsPage.SectionList ${WM_SETFONT} $UiFont 1
        SendMessage $mui.ComponentsPage.DescriptionTitle ${WM_SETFONT} $UiFont 1
        SendMessage $mui.ComponentsPage.Description ${WM_SETFONT} $UiFont 1
    ${EndIf}
    !endif

    ${If} $mui.UnConfirmPage.Text != 0
        SendMessage $mui.UnConfirmPage.Text ${WM_SETFONT} $UiFont 1
    ${EndIf}

    ${If} $mui.FinishPage.Text != 0
        SendMessage $mui.FinishPage.Title ${WM_SETFONT} $UiTitleFont 1
        SendMessage $mui.FinishPage.Text ${WM_SETFONT} $UiFont 1
    ${EndIf}
FunctionEnd

; ── 快捷方式：两个可选组件 ────────────────────────────────────────────────
; 做成组件而不是自绘页面：MUI 的组件页自带勾选框、说明文字与"全选/反选"，交互是系统原生的；
; 卸载段照旧无条件删除这两处——Delete 对不存在的文件是空操作，不必记住当初选了什么。

Section "主程序" SecMain
    SectionIn RO
    SetOutPath "$INSTDIR"
    ; 先看看有没有正在跑的实例：文件被占用时 NSIS 会直接失败，提示比"装到一半报错"友好。
    ; 静默安装（/S）不能弹模态框，否则自动化会卡在那里，所以只在交互模式下提示。
    ${IfNot} ${Silent}
        ${If} ${FileExists} "$INSTDIR\${APP_EXE}"
            nsExec::Exec 'tasklist /FI "IMAGENAME eq ${APP_EXE}" /NH'
            Pop $0
            ${If} $0 != "0"
                MessageBox MB_ICONEXCLAMATION|MB_OK "检测到 ${APP_DISPLAY} 可能正在运行。$\r$\n安装会覆盖程序文件，建议先关掉它再继续。"
            ${EndIf}
        ${EndIf}
    ${EndIf}

    File /r "${SOURCE_DIR}\*.*"

    WriteRegStr HKCU "Software\${APP_NAME}" "InstallDir" "$INSTDIR"
    WriteRegStr HKCU "${UNINST_KEY}" "DisplayName" "${APP_DISPLAY} ${APP_VERSION}"
    WriteRegStr HKCU "${UNINST_KEY}" "DisplayVersion" "${APP_VERSION}"
    WriteRegStr HKCU "${UNINST_KEY}" "Publisher" "${APP_PUBLISHER}"
    WriteRegStr HKCU "${UNINST_KEY}" "DisplayIcon" "$INSTDIR\${APP_ICON_EXE}"
    WriteRegStr HKCU "${UNINST_KEY}" "UninstallString" '"$INSTDIR\uninstall.exe"'
    WriteRegStr HKCU "${UNINST_KEY}" "QuietUninstallString" '"$INSTDIR\uninstall.exe" /S'
    WriteRegDWORD HKCU "${UNINST_KEY}" "NoModify" 1
    WriteRegDWORD HKCU "${UNINST_KEY}" "NoRepair" 1

    ; 让"设置 > 应用"里显示正确的体积，而不是 0 字节。
    ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
    IntFmt $0 "0x%08X" $0
    WriteRegDWORD HKCU "${UNINST_KEY}" "EstimatedSize" "$0"

    WriteUninstaller "$INSTDIR\uninstall.exe"
SectionEnd

!if ${APP_HAS_GUI} == 1
Section "桌面快捷方式" SecDesktop
    CreateShortCut "$DESKTOP\${APP_DISPLAY}.lnk" "$INSTDIR\${APP_EXE}" "" "$INSTDIR\${APP_EXE}" 0
SectionEnd

Section "开始菜单快捷方式" SecStartMenu
    ; 开始菜单是一个程序组：主程序 + 卸载入口，卸载时整组删掉。
    CreateDirectory "$SMPROGRAMS\${APP_DISPLAY}"
    CreateShortCut "$SMPROGRAMS\${APP_DISPLAY}\${APP_DISPLAY}.lnk" "$INSTDIR\${APP_EXE}" "" "$INSTDIR\${APP_EXE}" 0
    CreateShortCut "$SMPROGRAMS\${APP_DISPLAY}\卸载 ${APP_DISPLAY}.lnk" "$INSTDIR\uninstall.exe"
SectionEnd
!endif

Section "Uninstall"
!if ${APP_HAS_GUI} == 1
    Delete "$DESKTOP\${APP_DISPLAY}.lnk"
    Delete "$SMPROGRAMS\${APP_DISPLAY}\${APP_DISPLAY}.lnk"
    Delete "$SMPROGRAMS\${APP_DISPLAY}\卸载 ${APP_DISPLAY}.lnk"
    RMDir "$SMPROGRAMS\${APP_DISPLAY}"
!endif

    ; /r 删全部：程序目录里只有我们自己装进去的文件（windeployqt 的 DLL 也在其中）。
    RMDir /r "$INSTDIR"

    DeleteRegKey HKCU "${UNINST_KEY}"
    DeleteRegKey HKCU "Software\${APP_NAME}"
SectionEnd
