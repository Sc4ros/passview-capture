# Compiles HLSL entry points to C headers at build time with fxc.exe (Windows SDK).
# Build-time compilation means no runtime dependency on d3dcompiler_47.dll and no
# shader compile hitch at startup.

set(_pv_sdk_bin_hints "")
if(DEFINED ENV{WindowsSdkVerBinPath})
    list(APPEND _pv_sdk_bin_hints "$ENV{WindowsSdkVerBinPath}/x64")
endif()
if(CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION)
    list(APPEND _pv_sdk_bin_hints
        "C:/Program Files (x86)/Windows Kits/10/bin/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/x64")
endif()
file(GLOB _pv_sdk_bins LIST_DIRECTORIES true "C:/Program Files (x86)/Windows Kits/10/bin/10.*")
list(SORT _pv_sdk_bins COMPARE NATURAL ORDER DESCENDING)
foreach(_dir IN LISTS _pv_sdk_bins)
    list(APPEND _pv_sdk_bin_hints "${_dir}/x64")
endforeach()

find_program(PASSVIEW_FXC fxc HINTS ${_pv_sdk_bin_hints} REQUIRED)
message(STATUS "PassView: shader compiler ${PASSVIEW_FXC}")

function(passview_compile_shaders)
    cmake_parse_arguments(ARG "" "SOURCE;OUTPUT_DIR;OUT_HEADERS" "ENTRIES;INCLUDES" ${ARGN})
    file(MAKE_DIRECTORY "${ARG_OUTPUT_DIR}")
    set(_headers "")
    foreach(_entry IN LISTS ARG_ENTRIES)
        string(REPLACE ":" ";" _parts "${_entry}")
        list(GET _parts 0 _name)
        list(GET _parts 1 _profile)
        set(_out "${ARG_OUTPUT_DIR}/${_name}.h")
        add_custom_command(
            OUTPUT "${_out}"
            COMMAND "${PASSVIEW_FXC}" /nologo /O3 /WX /T ${_profile} /E ${_name}
                    /Vn g_${_name} /Fh "${_out}" "${ARG_SOURCE}"
            DEPENDS "${ARG_SOURCE}" ${ARG_INCLUDES}
            COMMENT "fxc ${_name} (${_profile})"
            VERBATIM)
        list(APPEND _headers "${_out}")
    endforeach()
    set(${ARG_OUT_HEADERS} "${_headers}" PARENT_SCOPE)
endfunction()
