cmake_minimum_required(VERSION 3.20)
project(folder-playlist VERSION 0.4.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 说明：一键脚本 scripts/build-windows.ps1 直接使用 cl.exe 编译（不依赖 CMake）。
# 本 CMakeLists.txt 供习惯 CMake 的用户手动指定 OBS 头文件目录与 libobs.lib 使用：
#   cmake -B build-cmake -DOBS_LIBOBS_INCLUDE_DIR=... -DOBS_CONFIG_INCLUDE_DIR=... -DLIBOBS_LIBRARY=...

set(OBS_LIBOBS_INCLUDE_DIR "" CACHE PATH "OBS libobs 头文件目录（包含 obs.h 的目录）")
set(OBS_CONFIG_INCLUDE_DIR "" CACHE PATH "生成的 obsconfig.h 所在目录")
set(OBS_SIMDE_INCLUDE_DIR "" CACHE PATH "可选：simde 头文件根目录（macOS arm64 需要）")
set(LIBOBS_LIBRARY "" CACHE FILEPATH "链接库路径（Windows 为生成的 libobs.lib，macOS 为 libobs.framework）")

add_library(folder-playlist MODULE
	src/plugin-main.cpp
	src/folder-playlist-source.cpp
	src/playlist.cpp
)
set_target_properties(folder-playlist PROPERTIES PREFIX "")

target_include_directories(folder-playlist PRIVATE
	"${OBS_LIBOBS_INCLUDE_DIR}"
	"${OBS_CONFIG_INCLUDE_DIR}"
)
if(OBS_SIMDE_INCLUDE_DIR)
	target_include_directories(folder-playlist PRIVATE "${OBS_SIMDE_INCLUDE_DIR}")
endif()

if(MSVC)
	target_compile_options(folder-playlist PRIVATE /utf-8 /EHsc /W3)
	target_compile_definitions(folder-playlist PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN)
endif()

if(LIBOBS_LIBRARY)
	target_link_libraries(folder-playlist PRIVATE "${LIBOBS_LIBRARY}")
endif()
