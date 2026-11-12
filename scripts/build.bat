@echo off
rem ==========================================================================
rem  Build + run tests (MSVC / NMake)
rem
rem  Usage:
rem    scripts\build.bat            Debug build, then run all tests
rem    scripts\build.bat Release    Release build, then run all tests
rem
rem  Why NMake instead of the "Visual Studio 17 2022" generator:
rem    the VS generator needs registry access to locate the toolchain. Under a
rem    restricted environment it fails with "No CMAKE_CXX_COMPILER could be
rem    found". NMake only needs cl.exe on PATH.
rem ==========================================================================
setlocal
set "CONFIG=%~1"
if "%CONFIG%"=="" set "CONFIG=Debug"

set "ROOT=%~dp0.."
set "BUILD=%ROOT%\build"
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"

if defined VCINSTALLDIR goto :configure
call :setup_msvc
if errorlevel 1 exit /b 1

:configure
rem FFmpeg 是可选的：设了环境变量 WPSREC_FFMPEG_ROOT（指向含 include/ 与 lib/ 的开发包）
rem 就顺带编译封装模块；不设则整块跳过，接口层与其余测试照常。
set "FFMPEG_OPT="
if defined WPSREC_FFMPEG_ROOT set "FFMPEG_OPT=-DWPSREC_WITH_FFMPEG=ON"

echo.
echo [1/3] configure  (%CONFIG%)
cmake -S "%ROOT%" -B "%BUILD%" -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=%CONFIG% -DWPSREC_BUILD_TESTS=ON -DWPSREC_FETCH_GTEST=ON %FFMPEG_OPT%
if errorlevel 1 exit /b 1

echo.
echo [2/3] build
cmake --build "%BUILD%"
if errorlevel 1 exit /b 1

echo.
echo [3/3] test
pushd "%BUILD%"
ctest --output-on-failure
set "RESULT=%ERRORLEVEL%"
popd

if not "%RESULT%"=="0" exit /b %RESULT%
echo.
echo all tests passed.
exit /b 0

:setup_msvc
if not exist "%VSWHERE%" (
    echo [x] vswhere.exe not found. Install Visual Studio 2022 with "Desktop development with C++".
    exit /b 1
)
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSPATH=%%i"
if not defined VSPATH (
    echo [x] MSVC toolchain not found. Add "Desktop development with C++" in VS Installer.
    exit /b 1
)
echo [i] toolchain: %VSPATH%
call "%VSPATH%\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 (
    echo [x] failed to initialise MSVC environment
    exit /b 1
)
exit /b 0
