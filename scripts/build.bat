@echo off
rem ==========================================================================
rem  Build + run tests. MSVC + Ninja, full feature set by default.
rem
rem  Usage:
rem    scripts\build.bat                    Debug, full build, run all tests
rem    scripts\build.bat Release            Release, full build, run all tests
rem    scripts\build.bat Debug --no-gui     cores and tests only, no Qt GUI
rem    scripts\build.bat --ffmpeg <dir> --qt <dir>    explicit dependency roots
rem
rem  "Full" means FFmpeg codec/mux layers + the CLI + the Qt GUI + every test.
rem  A missing dependency is an error here, not a silent downgrade: a build
rem  without FFmpeg produces a recorder that cannot encode anything.
rem
rem  Dependency roots are never hard-coded. Each one is resolved in this order:
rem    1. command line   --ffmpeg <dir> / --qt <dir>
rem    2. environment    HYDROCAP_FFMPEG_ROOT / HYDROCAP_QT_ROOT
rem    3. project-local  <repo>\third_party\ffmpeg, <repo>\third_party\Qt6
rem  Anything installed elsewhere has to come through 1 or 2, so a clone builds
rem  on another machine by setting two variables -- no path from the author's
rem  disk is baked in.
rem
rem  Keep this file ASCII-only. cmd parses a .bat with the active code page
rem  (936 here); UTF-8 Chinese decoded as GBK leaves stray bytes that act as
rem  & | > and split lines into bogus commands ("'nja' is not recognized").
rem
rem  Why Ninja and not NMake or the VS generator:
rem    NMake ignores `cmake --build --parallel` (it only prints "NMake does not
rem    support parallel builds"): measured 435 s full build vs 88 s with Ninja,
rem    13 s incremental. The VS generator needs registry access and fails with
rem    "No CMAKE_CXX_COMPILER could be found" in restricted shells.
rem ==========================================================================
setlocal EnableExtensions

rem Resolve the repo root BEFORE parsing arguments: `shift` also shifts %0, so
rem %~dp0 stops pointing at this script once a --ffmpeg/--qt pair is consumed.
rem Doing it here keeps the script location independent of the command line.
set "ROOT=%~dp0.."
for %%i in ("%ROOT%") do set "ROOT=%%~fi"
set "BUILD=%ROOT%\build"

set "CONFIG="
set "WITH_GUI=ON"
set "FFMPEG_ARG="
set "QT_ARG="

:parse_args
if "%~1"=="" goto :args_done
if /i "%~1"=="Debug"    set "CONFIG=Debug"
if /i "%~1"=="Release"  set "CONFIG=Release"
if /i "%~1"=="--no-gui" set "WITH_GUI=OFF"
if /i "%~1"=="--ffmpeg" (
    set "FFMPEG_ARG=%~2"
    shift
)
if /i "%~1"=="--qt" (
    set "QT_ARG=%~2"
    shift
)
shift
goto :parse_args
:args_done
if "%CONFIG%"=="" set "CONFIG=Debug"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"

if defined VCINSTALLDIR goto :deps
call :setup_msvc
if errorlevel 1 exit /b 1

rem -- FFmpeg dev package: argument > env > project-local third_party\ffmpeg --
:deps
if defined FFMPEG_ARG set "HYDROCAP_FFMPEG_ROOT=%FFMPEG_ARG%"
if defined HYDROCAP_FFMPEG_ROOT goto :ffmpeg_check
if exist "%ROOT%\third_party\ffmpeg\include\libavformat\avformat.h" (
    set "HYDROCAP_FFMPEG_ROOT=%ROOT%\third_party\ffmpeg"
    goto :ffmpeg_check
)
echo [x] FFmpeg dev package not located. Pick one:
echo       scripts\build.bat --ffmpeg ^<dir^>
echo       set HYDROCAP_FFMPEG_ROOT=^<dir^>
echo       place it at third_party\ffmpeg ^(with include\ and lib\ inside^)
echo     The directory must contain libavformat\avformat.h under include\.
exit /b 1

:ffmpeg_check
if not exist "%HYDROCAP_FFMPEG_ROOT%\include\libavformat\avformat.h" (
    echo [x] FFmpeg dev package not found: "%HYDROCAP_FFMPEG_ROOT%"
    echo     The directory must hold include\ and lib\.
    exit /b 1
)
if not exist "%HYDROCAP_FFMPEG_ROOT%\lib" (
    echo [x] "%HYDROCAP_FFMPEG_ROOT%\lib" is missing; the dev package needs both include\ and lib\.
    exit /b 1
)
set "DEPS_OPT=-DHYDROCAP_WITH_FFMPEG=ON -DHYDROCAP_FFMPEG_ROOT="%HYDROCAP_FFMPEG_ROOT%""

rem Prefer a local googletest checkout: FetchContent needs github.com, which some
rem networks block. third_party/ is git-ignored, so the copy never enters the repo.
set "GTEST_OPT="
if exist "%ROOT%\third_party\googletest-1.15.2\CMakeLists.txt" set "GTEST_OPT=-DFETCHCONTENT_SOURCE_DIR_GOOGLETEST="%ROOT%/third_party/googletest-1.15.2""

if /i not "%WITH_GUI%"=="ON" goto :skip_gui

rem -- Qt6: argument > env > project-local third_party\Qt6 --
if defined QT_ARG set "HYDROCAP_QT_ROOT=%QT_ARG%"
if defined HYDROCAP_QT_ROOT goto :qt_check
if exist "%ROOT%\third_party\Qt6\lib\cmake\Qt6" (
    set "HYDROCAP_QT_ROOT=%ROOT%\third_party\Qt6"
    goto :qt_check
)
echo [x] Qt6 not located. Pick one:
echo       scripts\build.bat --qt ^<dir^>
echo       set HYDROCAP_QT_ROOT=^<dir^>
echo       place it at third_party\Qt6 ^(the folder holding lib\cmake\Qt6^)
echo     Or pass --no-gui to build cores and tests only.
exit /b 1

:qt_check
if not exist "%HYDROCAP_QT_ROOT%\lib\cmake\Qt6" (
    echo [x] Qt6 not found: "%HYDROCAP_QT_ROOT%"
    echo     Point it at the folder that holds lib\cmake\Qt6.
    exit /b 1
)
set "DEPS_OPT=%DEPS_OPT% -DHYDROCAP_BUILD_GUI=ON -DHYDROCAP_QT_ROOT="%HYDROCAP_QT_ROOT%""
:skip_gui

set "NINJA_EXE="
where ninja >nul 2>nul && set "NINJA_EXE=ninja"
if not defined NINJA_EXE if exist "%VCINSTALLDIR%Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe" set "NINJA_EXE=%VCINSTALLDIR%Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
if not defined NINJA_EXE (
    echo [x] ninja.exe not found. Put ninja on PATH, or set VCINSTALLDIR to a Visual Studio install.
    exit /b 1
)

echo.
echo [1/3] configure  (%CONFIG%, GUI=%WITH_GUI%)
echo       ffmpeg: %HYDROCAP_FFMPEG_ROOT%
if /i "%WITH_GUI%"=="ON" echo       qt:     %HYDROCAP_QT_ROOT%
if defined GTEST_OPT echo       gtest:  %ROOT%\third_party\googletest-1.15.2 (local)
if not defined GTEST_OPT echo       gtest:  FetchContent (github)
cmake -S "%ROOT%" -B "%BUILD%" -G Ninja -DCMAKE_MAKE_PROGRAM="%NINJA_EXE%" -DCMAKE_BUILD_TYPE=%CONFIG% -DHYDROCAP_BUILD_TESTS=ON -DHYDROCAP_FETCH_GTEST=ON %DEPS_OPT% %GTEST_OPT%
if errorlevel 1 exit /b 1

echo.
echo [2/3] build
cmake --build "%BUILD%" --parallel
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
