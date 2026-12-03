# Softcam (https://github.com/tshino/softcam, MIT) with PassView patches: see README.md.
#
#   softcam_core        shared-memory frame buffer + sender API (linked into PassView.exe)
#   softcam_baseclasses DirectShow base classes (Microsoft SDK sample code, MIT)
#   softcam_filter      the DirectShow source filter (linked into the camera DLL)

set(_sc_defs UNICODE _UNICODE WIN32 _CRT_SECURE_NO_WARNINGS NOMINMAX)

add_library(softcam_core STATIC
    softcamcore/FrameBuffer.cpp softcamcore/FrameBuffer.h
    softcamcore/Misc.cpp softcamcore/Misc.h
    softcamcore/Watchdog.cpp softcamcore/Watchdog.h
    softcamcore/SenderAPI.cpp softcamcore/SenderAPI.h)
target_include_directories(softcam_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(softcam_core PRIVATE ${_sc_defs})
target_compile_options(softcam_core PRIVATE /W3 /utf-8)
target_link_libraries(softcam_core PUBLIC winmm)

file(GLOB _sc_base_sources CONFIGURE_DEPENDS baseclasses/*.cpp baseclasses/*.h)
add_library(softcam_baseclasses STATIC ${_sc_base_sources})
target_include_directories(softcam_baseclasses PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/baseclasses")
# Microsoft's 2001-era sample code: needs the min/max macros and non-strict C++ (string
# literals bound to CHAR*), for itself and for every file that includes streams.h.
target_compile_definitions(softcam_baseclasses PUBLIC UNICODE _UNICODE WIN32 _CRT_SECURE_NO_WARNINGS)
target_compile_options(softcam_baseclasses PRIVATE /W0 /utf-8 PUBLIC /permissive)
target_link_libraries(softcam_baseclasses PUBLIC strmiids winmm ole32 oleaut32 uuid advapi32 user32 gdi32)

add_library(softcam_filter STATIC softcamcore/DShowSoftcam.cpp softcamcore/DShowSoftcam.h)
target_compile_options(softcam_filter PRIVATE /W3 /utf-8)
target_link_libraries(softcam_filter PUBLIC softcam_core softcam_baseclasses)
