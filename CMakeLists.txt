cmake_minimum_required(VERSION 3.21)

project(Hyprwin VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
  message(FATAL_ERROR "Hyprwin targets Windows only.")
endif()

add_compile_definitions(UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
add_compile_definitions(WINVER=0x0A00 _WIN32_WINNT=0x0A00)

if(MSVC)
  add_compile_options(/W4 /permissive- /utf-8)
endif()

# Platform-independent core: layout engine, config, IPC.
add_library(hyprwin_core STATIC
  src/core/DwindleLayout.cpp
  src/core/Layout.cpp
  src/core/MasterLayout.cpp
  src/core/MonocleLayout.cpp
  src/core/Config.cpp
  src/core/WidgetManifest.cpp
  src/ipc/IpcServer.cpp
  src/ipc/IpcClient.cpp
)
target_include_directories(hyprwin_core PUBLIC src)

# The internal API shared by the core and every frontend (shared memory +
# change event + command pipe), so they stop polling.
add_library(hyprwin_api SHARED src/api/HyprwinApi.cpp)
target_include_directories(hyprwin_api PUBLIC src)

# The Win32 shell.
add_executable(hyprwin WIN32 src/main.cpp src/platform/win32/ShellWindows.cpp)
target_link_libraries(hyprwin PRIVATE hyprwin_core hyprwin_api dwmapi shell32)

# The shell surface: the centered terminal-style panel that owns the desktop.
add_executable(hyprshell WIN32 src/shell/hyprshell.cpp)
target_link_libraries(hyprshell PRIVATE hyprwin_core hyprwin_api gdi32 comdlg32 shell32)

# The bar: one window per monitor, thin frontend over the IPC pipe.
add_executable(hyprbar WIN32 src/bar/hyprbar.cpp)
target_link_libraries(hyprbar PRIVATE hyprwin_core hyprwin_api gdi32 shell32)

# The options panel: runtime options over IPC, file options over hyprwin.conf.
add_executable(hyprwin-settings WIN32 src/settings/hyprwinsettings.cpp)
target_link_libraries(hyprwin-settings PRIVATE hyprwin_core comctl32 comdlg32 shell32)

# Command-line IPC client.
add_executable(hyprwinctl tools/hyprwinctl.cpp)

option(HYPRWIN_BUILD_TESTS "Build Hyprwin tests" ON)
if(HYPRWIN_BUILD_TESTS)
  enable_testing()

  add_executable(layout_tests tests/LayoutTest.cpp)
  target_link_libraries(layout_tests PRIVATE hyprwin_core)
  add_test(NAME layout_tests COMMAND layout_tests)

  add_executable(widget_tests tests/WidgetManifestTest.cpp)
  target_link_libraries(widget_tests PRIVATE hyprwin_core)
  add_test(NAME widget_tests COMMAND widget_tests)

  add_executable(config_tests tests/ConfigTest.cpp)
  target_link_libraries(config_tests PRIVATE hyprwin_core)
  add_test(NAME config_tests COMMAND config_tests)
endif()
