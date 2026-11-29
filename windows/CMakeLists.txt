cmake_minimum_required(VERSION 3.22)
project(tch_ios_cam LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/utf-8 /W3 /MP)
    add_definitions(-D_CRT_SECURE_NO_WARNINGS)
endif()

include(FetchContent)

# Fetch Dear ImGui v1.91.5
FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG        v1.91.5
)
FetchContent_MakeAvailable(imgui)

add_library(imgui_dx11 STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp
)
target_include_directories(imgui_dx11 PUBLIC
    ${imgui_SOURCE_DIR}
    ${imgui_SOURCE_DIR}/backends
)

# Locate FFmpeg SDK (set -DFFMPEG_ROOT=C:/path/to/ffmpeg-shared-dev)
set(FFMPEG_ROOT "" CACHE PATH "Path to FFmpeg shared dev SDK (with include/, lib/, bin/)")
if(NOT FFMPEG_ROOT AND DEFINED ENV{FFMPEG_ROOT})
    set(FFMPEG_ROOT "$ENV{FFMPEG_ROOT}")
endif()

find_path(FFMPEG_INCLUDE_DIR libavcodec/avcodec.h HINTS "${FFMPEG_ROOT}/include")
find_library(AVCODEC_LIB  NAMES avcodec  HINTS "${FFMPEG_ROOT}/lib")
find_library(AVUTIL_LIB   NAMES avutil   HINTS "${FFMPEG_ROOT}/lib")
find_library(SWSCALE_LIB  NAMES swscale  HINTS "${FFMPEG_ROOT}/lib")

if(NOT FFMPEG_INCLUDE_DIR OR NOT AVCODEC_LIB OR NOT AVUTIL_LIB OR NOT SWSCALE_LIB)
    message(FATAL_ERROR "FFmpeg SDK not found. Pass -DFFMPEG_ROOT=<path-to-ffmpeg-shared-dev>")
endif()

# 1. Core Library
add_library(tch_core STATIC
    core/usbmux_client.cpp
    core/wifi_discovery.cpp
    core/vcam_writer.cpp
    core/video_decoder.cpp
    core/stream_client.cpp
)
target_include_directories(tch_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/core
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared
    ${FFMPEG_INCLUDE_DIR}
)
target_link_libraries(tch_core PUBLIC
    ${AVCODEC_LIB}
    ${AVUTIL_LIB}
    ${SWSCALE_LIB}
    ws2_32
)

# 2. Main Desktop App (tch_ios_cam.exe)
add_executable(tch_ios_cam WIN32
    app/main.cpp
)
target_link_libraries(tch_ios_cam PRIVATE
    tch_core
    imgui_dx11
    d3d11
    dxgi
    shell32
    advapi32
)

# 3. DirectShow Virtual Camera COM Filter (TchVirtualCam.ax)
add_library(TchVirtualCam SHARED
    vcam/vcam_filter.cpp
    vcam/TchVirtualCam.def
)
set_target_properties(TchVirtualCam PROPERTIES
    OUTPUT_NAME "TchVirtualCam"
    SUFFIX ".ax"
)
target_include_directories(TchVirtualCam PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared
)
target_link_libraries(TchVirtualCam PRIVATE
    strmiids
    ole32
    oleaut32
    uuid
    winmm
)

# Copy FFmpeg runtime DLLs next to tch_ios_cam.exe after build
if(EXISTS "${FFMPEG_ROOT}/bin")
    file(GLOB FFMPEG_DLLS "${FFMPEG_ROOT}/bin/*.dll")
    foreach(DLL ${FFMPEG_DLLS})
        add_custom_command(TARGET tch_ios_cam POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${DLL}" "$<TARGET_FILE_DIR:tch_ios_cam>"
        )
    endforeach()
endif()
