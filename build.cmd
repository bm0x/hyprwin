@echo off
setlocal EnableExtensions
cd /d "%~dp0"

rem ============================================================
rem  Hyprwin build driver: compile, test and package (WiX MSI)
rem
rem    build.cmd            build + run all tests
rem    build.cmd build      compile only
rem    build.cmd test       build + run all tests
rem    build.cmd package    build + test + dist\hyprwin-<ver>.msi
rem    build.cmd get-wix    download portable WiX v3.14 to tools\wix
rem    build.cmd clean      remove build\ and dist\
rem ============================================================

set "VERSION=0.3.0"
set "TOOLCHAIN=C:\hyprwin-tc\mingw64\bin"
if exist "%TOOLCHAIN%\g++.exe" set "PATH=%TOOLCHAIN%;%PATH%"

set "ACTION=%~1"
if "%ACTION%"=="" set "ACTION=all"

if /i "%ACTION%"=="clean" goto :clean
if /i "%ACTION%"=="get-wix" goto :get_wix

where g++ >nul 2>nul
if errorlevel 1 (
  echo [build] ERROR: g++ not found.
  echo         Install a MinGW-w64 toolchain or place it in %TOOLCHAIN%
  exit /b 1
)

if not exist build mkdir build

call :build_all
if errorlevel 1 exit /b 1

if /i "%ACTION%"=="build" goto :done_build

call :run_tests
if errorlevel 1 exit /b 1

if /i "%ACTION%"=="test" goto :done_tests
if /i "%ACTION%"=="all" goto :done_tests
if /i "%ACTION%"=="package" goto :do_package

echo Unknown action "%ACTION%". Use: build ^| test ^| package ^| get-wix ^| clean
exit /b 1

:done_build
echo [build] OK - binaries in build\
exit /b 0

:done_tests
echo [test]  OK - all test suites passed
exit /b 0

:do_package
call :package
exit /b %errorlevel%

:build_all
echo [build] compiling hyprwin_api.dll
g++ -std=c++20 -Wall -Wextra -DWINVER=0x0A00 -D_WIN32_WINNT=0x0A00 -static -shared -Isrc ^
    src\api\HyprwinApi.cpp ^
    -o build\hyprwin_api.dll -ladvapi32 -Wl,--out-implib,build\libhyprwin_api.a
if errorlevel 1 exit /b 1

echo [build] compiling hyprwin.exe
g++ -std=c++20 -Wall -Wextra -DWINVER=0x0A00 -D_WIN32_WINNT=0x0A00 -static -municode -mwindows -Isrc ^
    src\main.cpp src\ipc\IpcServer.cpp src\ipc\IpcClient.cpp src\core\Config.cpp ^
    src\core\DwindleLayout.cpp src\core\Layout.cpp src\core\MasterLayout.cpp ^
    src\core\MonocleLayout.cpp src\core\WidgetManifest.cpp ^
    src\platform\win32\ShellWindows.cpp ^
    -o build\hyprwin.exe -ldwmapi -lshell32 -ladvapi32 -Lbuild -lhyprwin_api
if errorlevel 1 exit /b 1

echo [build] compiling hyprshell.exe
g++ -std=c++20 -Wall -Wextra -DWINVER=0x0A00 -D_WIN32_WINNT=0x0A00 -static -municode -mwindows -Isrc ^
    src\shell\hyprshell.cpp src\ipc\IpcClient.cpp src\core\Config.cpp ^
    src\core\WidgetManifest.cpp ^
    -o build\hyprshell.exe -ld2d1 -ldwrite -ldwmapi -lole32 -luuid -lcomdlg32 -lshell32 -Lbuild -lhyprwin_api
if errorlevel 1 exit /b 1

if exist packaging\fonts xcopy /e /i /y /q packaging\fonts build\fonts >nul
echo [build] compiling hyprbar.exe
g++ -std=c++20 -Wall -Wextra -DWINVER=0x0A00 -D_WIN32_WINNT=0x0A00 -static -municode -mwindows -Isrc ^
    src\bar\hyprbar.cpp src\ipc\IpcClient.cpp src\core\Config.cpp ^
    -o build\hyprbar.exe -ld2d1 -ldwrite -ldwmapi -lole32 -loleaut32 -lwbemuuid -luuid -lgdi32 -lshell32 -Lbuild -lhyprwin_api
if errorlevel 1 exit /b 1

echo [build] compiling hyprwin-settings.exe
g++ -std=c++20 -Wall -Wextra -DWINVER=0x0A00 -D_WIN32_WINNT=0x0A00 -static -municode -mwindows -Isrc ^
    src\settings\hyprwinsettings.cpp src\ipc\IpcClient.cpp src\core\Config.cpp ^
    -o build\hyprwin-settings.exe -ld2d1 -ldwrite -ldwmapi -lcomdlg32 -lshell32 -luuid
if errorlevel 1 exit /b 1

echo [build] compiling hyprwinctl.exe
g++ -std=c++20 -Wall -Wextra -DWINVER=0x0A00 -D_WIN32_WINNT=0x0A00 -static -Isrc ^
    tools\hyprwinctl.cpp src\ipc\IpcClient.cpp ^
    -o build\hyprwinctl.exe
if errorlevel 1 exit /b 1

echo [build] compiling HyprwinLauncher.exe
g++ -std=c++20 -Wall -Wextra -DWINVER=0x0A00 -D_WIN32_WINNT=0x0A00 -static -municode -mwindows -Os -Isrc ^
    src\launcher\launcher.cpp ^
    -o build\HyprwinLauncher.exe -lshell32
if errorlevel 1 exit /b 1

echo [build] compiling test suites
g++ -std=c++20 -Wall -Wextra -DWINVER=0x0A00 -D_WIN32_WINNT=0x0A00 -static -Isrc ^
    tests\LayoutTest.cpp src\core\DwindleLayout.cpp src\core\Layout.cpp ^
    src\core\MasterLayout.cpp src\core\MonocleLayout.cpp src\core\Config.cpp ^
    -o build\layout_tests.exe
if errorlevel 1 exit /b 1

g++ -std=c++20 -Wall -Wextra -DWINVER=0x0A00 -D_WIN32_WINNT=0x0A00 -static -Isrc ^
    tests\WidgetManifestTest.cpp src\core\WidgetManifest.cpp ^
    -o build\widget_tests.exe
if errorlevel 1 exit /b 1

g++ -std=c++20 -Wall -Wextra -DWINVER=0x0A00 -D_WIN32_WINNT=0x0A00 -static -Isrc ^
    tests\ConfigTest.cpp src\core\Config.cpp ^
    -o build\config_tests.exe
if errorlevel 1 exit /b 1

exit /b 0

:run_tests
echo [test]  layout_tests
build\layout_tests.exe
if errorlevel 1 (
  echo [test]  FAILED: layout_tests
  exit /b 1
)

echo [test]  widget_tests
build\widget_tests.exe
if errorlevel 1 (
  echo [test]  FAILED: widget_tests
  exit /b 1
)

echo [test]  config_tests
build\config_tests.exe
if errorlevel 1 (
  echo [test]  FAILED: config_tests
  exit /b 1
)

exit /b 0

:find_wix
set "WIXBIN="
if exist "tools\wix\candle.exe" set "WIXBIN=%CD%\tools\wix"
if not defined WIXBIN if defined WIX if exist "%WIX%bin\candle.exe" set "WIXBIN=%WIX%bin"
if not defined WIXBIN if defined WIX if exist "%WIX%candle.exe" set "WIXBIN=%WIX%"
if not defined WIXBIN (
  for /f "delims=" %%I in ('where candle.exe 2^>nul') do if not defined WIXBIN set "WIXBIN=%%~dpI"
)
exit /b 0

:package
call :find_wix
if not defined WIXBIN (
  echo [package] WiX Toolset v3 not found.
  echo           Run "build.cmd get-wix" to fetch the portable binaries into tools\wix,
  echo           or install WiX v3.14 and set the WIX environment variable.
  exit /b 1
)

if not exist dist mkdir dist

echo [package] candle ^(arch x64, version %VERSION%^)
"%WIXBIN%\candle.exe" -nologo -arch x64 -dVersion=%VERSION% -out "build\hyprwin.wixobj" "packaging\hyprwin.wxs"
if errorlevel 1 exit /b 1

echo [package] light ^(WixUI_Minimal^)
"%WIXBIN%\light.exe" -nologo -ext WixUIExtension -b "%CD%" -out "dist\hyprwin-%VERSION%.msi" "build\hyprwin.wixobj"
if errorlevel 1 exit /b 1

echo [package] OK - dist\hyprwin-%VERSION%.msi
exit /b 0

:get_wix
if exist "tools\wix\candle.exe" (
  echo [get-wix] already present in tools\wix
  exit /b 0
)
if not exist tools mkdir tools
echo [get-wix] downloading WiX v3.14.1 portable binaries...
powershell -NoProfile -ExecutionPolicy Bypass -Command ^
  "$ProgressPreference='SilentlyContinue'; Invoke-WebRequest -Uri 'https://github.com/wixtoolset/wix3/releases/download/wix3141rtm/wix314-binaries.zip' -OutFile 'tools\wix314-binaries.zip' -UseBasicParsing"
if errorlevel 1 (
  echo [get-wix] download failed
  exit /b 1
)
echo [get-wix] extracting...
powershell -NoProfile -ExecutionPolicy Bypass -Command ^
  "Expand-Archive -Path 'tools\wix314-binaries.zip' -DestinationPath 'tools\wix' -Force"
if errorlevel 1 (
  echo [get-wix] extraction failed
  exit /b 1
)
del tools\wix314-binaries.zip
if not exist "tools\wix\candle.exe" (
  echo [get-wix] unexpected archive layout ^(no candle.exe^)
  exit /b 1
)
echo [get-wix] OK - WiX is ready in tools\wix
exit /b 0

:clean
if exist build rmdir /s /q build
if exist dist rmdir /s /q dist
echo [clean] removed build\ and dist\
exit /b 0
