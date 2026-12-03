cmake_minimum_required(VERSION 3.25)

project(PassView
    VERSION 0.2.0
    DESCRIPTION "Zero-latency capture card viewer & virtual camera for Windows"
    HOMEPAGE_URL "https://github.com/Sc4ros/passview-capture"
    LANGUAGES CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "PassView only targets Windows x64.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# Static CRT: PassView.exe runs without installing the VC++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

find_package(imgui CONFIG REQUIRED)
find_package(libjpeg-turbo CONFIG REQUIRED)
find_package(NanoSVG CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)

include(cmake/CompileShaders.cmake)

set(PASSVIEW_SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/shaders")
passview_compile_shaders(
    SOURCE   "${CMAKE_CURRENT_SOURCE_DIR}/src/render/Shaders.hlsl"
    OUTPUT_DIR "${PASSVIEW_SHADER_DIR}"
    ENTRIES  VSFullscreen:vs_5_0 PSYuy2:ps_5_0 PSNv12:ps_5_0 PSPlanar:ps_5_0 PSBlit:ps_5_0
    OUT_HEADERS PASSVIEW_SHADER_HEADERS)

add_executable(PassView WIN32
    src/main.cpp
    src/app/App.cpp
    src/app/App.h
    src/app/CommandLine.cpp
    src/app/CommandLine.h
    src/app/Window.cpp
    src/app/Window.h
    src/app/resource.h
    src/config/Settings.cpp
    src/config/Settings.h
    src/capture/CaptureTypes.cpp
    src/capture/CaptureTypes.h
    src/capture/DeviceEnum.cpp
    src/capture/DeviceEnum.h
    src/capture/MfCapture.cpp
    src/capture/MfCapture.h
    src/pipeline/Frames.h
    src/pipeline/LatencyStats.cpp
    src/pipeline/LatencyStats.h
    src/pipeline/MjpegDecoder.cpp
    src/pipeline/MjpegDecoder.h
    src/pipeline/VideoPipeline.cpp
    src/pipeline/VideoPipeline.h
    src/render/Renderer.cpp
    src/render/Renderer.h
    src/render/Shaders.hlsl
    src/ui/StatsOverlay.cpp
    src/ui/StatsOverlay.h
    src/ui/Icons.h
    src/ui/SvgTexture.cpp
    src/ui/SvgTexture.h
    src/ui/Theme.cpp
    src/ui/Theme.h
    src/ui/UiLayer.cpp
    src/ui/UiLayer.h
    src/ui/Widgets.cpp
    src/ui/Widgets.h
    src/util/HResult.cpp
    src/util/HResult.h
    src/util/Log.cpp
    src/util/Log.h
    src/util/Strings.h
    src/util/Threading.cpp
    src/util/Threading.h
    src/util/Time.h
    src/app/PassView.rc
    src/app/PassView.manifest
    ${PASSVIEW_SHADER_HEADERS})

set_source_files_properties(src/render/Shaders.hlsl PROPERTIES HEADER_FILE_ONLY TRUE)

target_include_directories(PassView PRIVATE src "${PASSVIEW_SHADER_DIR}")

target_compile_definitions(PassView PRIVATE
    UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS
    WIN32_LEAN_AND_MEAN NOMINMAX
    _WIN32_WINNT=0x0A00 WINVER=0x0A00 NTDDI_VERSION=0x0A00000C
    PASSVIEW_VERSION="${PROJECT_VERSION}")

target_compile_options(PassView PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus /MP)
# Keep symbols for Release crash dumps without bloating the exe.
target_link_options(PassView PRIVATE $<$<CONFIG:Release>:/DEBUG /OPT:REF /OPT:ICF>)

target_link_libraries(PassView PRIVATE
    imgui::imgui
    NanoSVG::nanosvg NanoSVG::nanosvgrast
    nlohmann_json::nlohmann_json
    $<IF:$<TARGET_EXISTS:libjpeg-turbo::turbojpeg-static>,libjpeg-turbo::turbojpeg-static,libjpeg-turbo::turbojpeg>
    d3d11 dxgi dxguid dwmapi
    mfplat mf mfreadwrite mfuuid
    avrt shlwapi shell32 ole32 winmm)
