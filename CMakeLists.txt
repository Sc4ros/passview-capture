cmake_minimum_required(VERSION 3.25)

project(PassView
    VERSION 1.3.14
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
find_package(ncnn CONFIG REQUIRED)

include(cmake/CompileShaders.cmake)

option(PASSVIEW_BUILD_TOOLS "Build developer tools (camtest, fgtest)" ON)

# Shared version strings for the .rc files.
set(PASSVIEW_VERSION_DEFS
    PASSVIEW_VERSION="${PROJECT_VERSION}"
    PASSVIEW_VERSION_STR="${PROJECT_VERSION}"
    PASSVIEW_VERSION_RC=${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0)

add_subdirectory(third_party/softcam)

set(PASSVIEW_SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/shaders")
passview_compile_shaders(
    SOURCE   "${CMAKE_CURRENT_SOURCE_DIR}/src/render/Shaders.hlsl"
    OUTPUT_DIR "${PASSVIEW_SHADER_DIR}"
    ENTRIES  VSFullscreen:vs_5_0 PSYuy2:ps_5_0 PSNv12:ps_5_0 PSPlanar:ps_5_0 PSBlit:ps_5_0 PSBlitSharp:ps_5_0
    OUT_HEADERS PASSVIEW_SHADER_HEADERS)
passview_compile_shaders(
    SOURCE   "${CMAKE_CURRENT_SOURCE_DIR}/src/render/Deblock.hlsl"
    OUTPUT_DIR "${PASSVIEW_SHADER_DIR}"
    ENTRIES  CSDeblock:cs_5_0
    OUT_HEADERS PASSVIEW_DEBLOCK_SHADER_HEADERS)
passview_compile_shaders(
    SOURCE   "${CMAKE_CURRENT_SOURCE_DIR}/src/render/JpegDecode.hlsl"
    OUTPUT_DIR "${PASSVIEW_SHADER_DIR}"
    ENTRIES  CSJpegHuffman:cs_5_0 CSJpegIdct:cs_5_0
    OUT_HEADERS PASSVIEW_JPEG_SHADER_HEADERS)
passview_compile_shaders(
    SOURCE   "${CMAKE_CURRENT_SOURCE_DIR}/src/render/Rife.hlsl"
    OUTPUT_DIR "${PASSVIEW_SHADER_DIR}"
    INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}/src/render/SampleSharp.hlsli"
    ENTRIES  CSRifeDown:cs_5_0 CSRifeOverlay:cs_5_0 CSRifeWarp:cs_5_0
    OUT_HEADERS PASSVIEW_RIFE_SHADER_HEADERS)
passview_compile_shaders(
    SOURCE   "${CMAKE_CURRENT_SOURCE_DIR}/src/render/Predict.hlsl"
    OUTPUT_DIR "${PASSVIEW_SHADER_DIR}"
    INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}/src/render/SampleSharp.hlsli"
    ENTRIES  CSPredictTiny:cs_5_0 CSPredictLetters:cs_5_0 CSPredictPanels:cs_5_0 CSPredictDisplay:cs_5_0 CSPredictDisplayGrow:cs_5_0
             CSPredictDisplayShrink:cs_5_0 CSPredictStrokes:cs_5_0 CSPredictFixed:cs_5_0 CSPredictCut:cs_5_0
             CSPredictSmall:cs_5_0 CSPredictMotionX:cs_5_0 CSPredictMotionY:cs_5_0 CSPredictOverlay:cs_5_0 CSPredictFront:cs_5_0
             CSPredictHandOn:cs_5_0 CSPredictMask:cs_5_0 CSPredictOutline:cs_5_0 CSPredictShorten:cs_5_0
             CSPredictShortenSmooth:cs_5_0 CSPredictDraw:cs_5_0
    OUT_HEADERS PASSVIEW_PREDICT_SHADER_HEADERS)
passview_compile_shaders(
    SOURCE   "${CMAKE_CURRENT_SOURCE_DIR}/src/vcam/CameraPack.hlsl"
    OUTPUT_DIR "${PASSVIEW_SHADER_DIR}"
    ENTRIES  CSPackBgr:cs_5_0
    OUT_HEADERS PASSVIEW_CAMERA_SHADER_HEADERS)

# ---------------------------------------------------------------------------------------------
# RIFE ("Qualité IA" generated frames): ncnn + Vulkan on its own thread. The GLSL of RIFE's custom
# warp layer is embedded as text (ncnn compiles it at load time), as rife-ncnn-vulkan does.
set(PASSVIEW_RIFE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/rife")
set(PASSVIEW_RIFE_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/rife")
file(MAKE_DIRECTORY "${PASSVIEW_RIFE_GEN_DIR}")
set(PASSVIEW_RIFE_COMP_HEADERS "")
foreach(_comp warp warp_pack4)
    set(_hdr "${PASSVIEW_RIFE_GEN_DIR}/${_comp}.comp.hex.h")
    add_custom_command(
        OUTPUT "${_hdr}"
        COMMAND ${CMAKE_COMMAND} -DSHADER_SRC=${PASSVIEW_RIFE_DIR}/${_comp}.comp -DSHADER_COMP_HEADER=${_hdr}
                -P "${PASSVIEW_RIFE_DIR}/generate_shader_comp_header.cmake"
        DEPENDS "${PASSVIEW_RIFE_DIR}/${_comp}.comp" "${PASSVIEW_RIFE_DIR}/generate_shader_comp_header.cmake"
        WORKING_DIRECTORY "${PASSVIEW_RIFE_GEN_DIR}"
        COMMENT "RIFE shader ${_comp}.comp"
        VERBATIM)
    list(APPEND PASSVIEW_RIFE_COMP_HEADERS "${_hdr}")
endforeach()
add_library(passview_rife STATIC
    src/render/RifeEngine.cpp
    src/render/RifeEngine.h
    third_party/rife/rife_warp.cpp
    third_party/rife/rife_warp.h
    ${PASSVIEW_RIFE_COMP_HEADERS})
target_include_directories(passview_rife PRIVATE src "${PASSVIEW_RIFE_DIR}" "${PASSVIEW_RIFE_GEN_DIR}")
target_compile_definitions(passview_rife PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
target_compile_options(passview_rife PRIVATE /W3 /utf-8 /MP)
target_link_libraries(passview_rife PUBLIC ncnn)

add_executable(PassView WIN32
    src/main.cpp
    src/app/App.cpp
    src/app/App.h
    src/app/CommandLine.cpp
    src/app/CommandLine.h
    src/app/Window.cpp
    src/app/Window.h
    src/app/resource.h
    src/app/UpdateCheck.cpp
    src/app/UpdateCheck.h
    src/config/Settings.cpp
    src/config/Settings.h
    src/capture/CaptureTypes.cpp
    src/audio/AudioDevices.cpp
    src/audio/AudioDevices.h
    src/audio/AudioEngine.cpp
    src/audio/AudioEngine.h
    src/capture/CaptureTypes.h
    src/capture/DeviceEnum.cpp
    src/capture/DeviceEnum.h
    src/capture/MfCapture.cpp
    src/capture/MfCapture.h
    src/capture/TestSource.cpp
    src/capture/UsbLink.cpp
    src/capture/UsbLink.h
    src/capture/TestSource.h
    src/pipeline/Frames.h
    src/pipeline/LatencyStats.cpp
    src/pipeline/DisplayTracker.cpp
    src/pipeline/LatencyStats.h
    src/pipeline/JpegGpu.cpp
    src/pipeline/JpegGpu.h
    src/pipeline/JpegStrips.cpp
    src/pipeline/JpegStrips.h
    src/pipeline/MjpegDecoder.cpp
    src/pipeline/MjpegDecoder.h
    src/pipeline/VideoPipeline.cpp
    src/pipeline/VideoPipeline.h
    src/render/FrameGen.cpp
    src/render/Cadence.cpp
    src/render/Cadence.h
    src/render/Deblock.hlsl
    src/render/JpegDecode.hlsl
    src/render/JpegGpuDecoder.cpp
    src/render/JpegGpuDecoder.h
    src/render/FrameGen.h
    src/render/FrameSignature.cpp
    src/render/FrameSignature.h
    src/render/Predict.hlsl
    src/render/Predictor.cpp
    src/render/Predictor.h
    src/render/Rife.hlsl
    src/render/RifeModel.rc
    src/render/SampleSharp.hlsli
    src/render/SceneLayers.cpp
    src/render/SceneLayers.h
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
    src/util/Half.cpp
    src/util/Half.h
    src/util/Log.cpp
    src/util/Log.h
    src/util/Strings.h
    src/util/Threading.cpp
    src/util/Threading.h
    src/util/Time.h
    src/vcam/CameraIds.h
    src/vcam/CameraOutput.cpp
    src/vcam/CameraOutput.h
    src/vcam/CameraPack.hlsl
    src/vcam/CameraRegistration.cpp
    src/vcam/CameraRegistration.h
    src/vcam/PlaceholderImage.cpp
    src/vcam/PlaceholderImage.h
    src/app/PassView.rc
    src/app/PassView.manifest
    ${PASSVIEW_SHADER_HEADERS}
    ${PASSVIEW_RIFE_SHADER_HEADERS}
    ${PASSVIEW_PREDICT_SHADER_HEADERS}
    ${PASSVIEW_CAMERA_SHADER_HEADERS}
    ${PASSVIEW_DEBLOCK_SHADER_HEADERS}
    ${PASSVIEW_JPEG_SHADER_HEADERS})

set_source_files_properties(src/render/Shaders.hlsl src/render/Rife.hlsl src/render/Predict.hlsl src/render/Deblock.hlsl src/render/JpegDecode.hlsl src/vcam/CameraPack.hlsl
    PROPERTIES HEADER_FILE_ONLY TRUE)

target_include_directories(PassView PRIVATE src "${PASSVIEW_SHADER_DIR}")

target_compile_definitions(PassView PRIVATE
    UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS
    WIN32_LEAN_AND_MEAN NOMINMAX
    _WIN32_WINNT=0x0A00 WINVER=0x0A00 NTDDI_VERSION=0x0A00000C
    ${PASSVIEW_VERSION_DEFS})

target_compile_options(PassView PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus /MP)
# Keep symbols for Release crash dumps without bloating the exe.
target_link_options(PassView PRIVATE $<$<CONFIG:Release>:/DEBUG /OPT:REF /OPT:ICF>)

target_link_libraries(PassView PRIVATE
    imgui::imgui
    NanoSVG::nanosvg NanoSVG::nanosvgrast
    nlohmann_json::nlohmann_json
    $<IF:$<TARGET_EXISTS:libjpeg-turbo::turbojpeg-static>,libjpeg-turbo::turbojpeg-static,libjpeg-turbo::turbojpeg>
    softcam_core
    passview_rife
    d3d11 dxgi dxguid dwmapi
    mfplat mf mfreadwrite mfuuid
    avrt shlwapi shell32 ole32 winmm windowscodecs cfgmgr32 propsys winhttp)
# The camera DLL ships next to PassView.exe.
add_dependencies(PassView PassViewCamera)

# ---------------------------------------------------------------------------------------------
# PassViewCamera.dll: the DirectShow virtual webcam (patched Softcam filter).
add_library(PassViewCamera SHARED
    src/vcam/CameraDll.cpp
    src/vcam/CameraIds.h
    src/vcam/CameraResource.h
    src/vcam/Placeholder.cpp
    src/vcam/PlaceholderImage.cpp
    src/vcam/PlaceholderImage.h
    src/vcam/PassViewCamera.def
    src/vcam/PassViewCamera.rc)
target_include_directories(PassViewCamera PRIVATE src)
target_compile_definitions(PassViewCamera PRIVATE ${PASSVIEW_VERSION_DEFS})
target_compile_options(PassViewCamera PRIVATE /W4 /utf-8 /MP)
target_link_options(PassViewCamera PRIVATE $<$<CONFIG:Release>:/DEBUG /OPT:REF /OPT:ICF>)
target_link_libraries(PassViewCamera PRIVATE softcam_filter windowscodecs)
# Same directory as PassView.exe: both targets live in this CMakeLists.

if(PASSVIEW_BUILD_TOOLS)
    add_executable(camtest tools/camtest/camtest.cpp)
    target_compile_options(camtest PRIVATE /W3 /utf-8)
    target_link_libraries(camtest PRIVATE softcam_baseclasses)

    # Offline check of frame generation (synthetic 30 fps game, PSNR against the true picture).
    add_executable(fgtest tools/fgtest/fgtest.cpp src/render/Cadence.cpp src/render/FrameGen.cpp src/render/FrameSignature.cpp
        src/render/Predictor.cpp src/render/SceneLayers.cpp src/pipeline/DisplayTracker.cpp
        src/render/RifeModel.rc src/util/HResult.cpp src/util/Half.cpp src/util/Log.cpp src/util/Threading.cpp src/pipeline/JpegStrips.cpp
        src/pipeline/JpegGpu.cpp src/render/JpegGpuDecoder.cpp
        ${PASSVIEW_RIFE_SHADER_HEADERS} ${PASSVIEW_PREDICT_SHADER_HEADERS} ${PASSVIEW_SHADER_HEADERS} ${PASSVIEW_DEBLOCK_SHADER_HEADERS} ${PASSVIEW_JPEG_SHADER_HEADERS})
    target_include_directories(fgtest PRIVATE src "${PASSVIEW_SHADER_DIR}")
    target_compile_definitions(fgtest PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
    target_compile_options(fgtest PRIVATE /W4 /permissive- /utf-8 /MP)
    target_link_libraries(fgtest PRIVATE passview_rife d3d11 dxgi windowscodecs ole32 shell32 avrt winmm
        $<IF:$<TARGET_EXISTS:libjpeg-turbo::turbojpeg-static>,libjpeg-turbo::turbojpeg-static,libjpeg-turbo::turbojpeg>)
endif()
