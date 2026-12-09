cmake_minimum_required(VERSION 3.20)
project(HpMouseLiquidGlass LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Static CRT (/MT) for single-file zero-dependency Release EXE
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    add_compile_options(/utf-8)
endif()

# ---- Locate Windows SDK fxc.exe for offline HLSL compilation ----
file(GLOB FXC_CANDIDATES
    "C:/Program Files (x86)/Windows Kits/10/bin/*/x64/fxc.exe"
)
list(SORT FXC_CANDIDATES ORDER DESCENDING)
find_program(FXC_EXECUTABLE NAMES fxc HINTS ${FXC_CANDIDATES} REQUIRED)
message(STATUS "Using HLSL compiler: ${FXC_EXECUTABLE}")

set(SHADER_SRC "${CMAKE_CURRENT_SOURCE_DIR}/shaders/liquid_glass.hlsl")
set(SHADER_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders")
file(MAKE_DIRECTORY "${SHADER_GEN_DIR}")

function(compile_hlsl_header HEADER_NAME ENTRY PROFILE VAR_NAME)
    set(OUT_FILE "${SHADER_GEN_DIR}/${HEADER_NAME}")
    add_custom_command(
        OUTPUT "${OUT_FILE}"
        COMMAND "${FXC_EXECUTABLE}" /nologo /O3 /T ${PROFILE} /E ${ENTRY} /Vn ${VAR_NAME} /Fh "${OUT_FILE}" "${SHADER_SRC}"
        DEPENDS "${SHADER_SRC}"
        COMMENT "Compiling HLSL ${ENTRY} (${PROFILE}) -> ${HEADER_NAME}"
        VERBATIM
    )
    list(APPEND GENERATED_SHADER_HEADERS "${OUT_FILE}")
    set(GENERATED_SHADER_HEADERS "${GENERATED_SHADER_HEADERS}" PARENT_SCOPE)
endfunction()

compile_hlsl_header("vs_fullscreen.h"    "VS_Fullscreen"     "vs_5_0" "g_VS_Fullscreen")
compile_hlsl_header("ps_kawase_down.h"   "PS_KawaseDown"     "ps_5_0" "g_PS_KawaseDown")
compile_hlsl_header("ps_kawase_up.h"     "PS_KawaseUp"       "ps_5_0" "g_PS_KawaseUp")
compile_hlsl_header("ps_liquid_glass.h"  "PS_LiquidGlass"    "ps_5_0" "g_PS_LiquidGlass")
compile_hlsl_header("ps_minimal_frost.h" "PS_MinimalFrost"   "ps_5_0" "g_PS_MinimalFrost")
compile_hlsl_header("ps_avg_luma.h"      "PS_AvgBackdrop1x1" "ps_5_0" "g_PS_AvgBackdrop1x1")

# ---- Vendored hidapi (Windows static single-TU backend) ----
add_library(hidapi STATIC
    third_party/hidapi/windows/hid.c
)
target_include_directories(hidapi PUBLIC
    third_party/hidapi/hidapi
    third_party/hidapi/windows
)
target_compile_definitions(hidapi
    PUBLIC HID_API_NO_EXPORT_DEFINE
    PRIVATE _CRT_SECURE_NO_WARNINGS
)
target_link_libraries(hidapi PUBLIC cfgmgr32 setupapi)

# ---- Phase 1 CLI HID Probe Tool ----
add_executable(hp_hid_probe
    src/hid_probe_main.cpp
    src/hp_hid.cpp
    src/hp_hid.h
)
target_compile_definitions(hp_hid_probe PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_link_libraries(hp_hid_probe PRIVATE hidapi)
if(MSVC)
    target_compile_options(hp_hid_probe PRIVATE /W4 /EHsc)
endif()

# ---- Main App: HP Creator 2.4G Mouse Liquid Glass Battery Monitor ----
add_executable(HpMouseBatteryGlass WIN32
    src/main.cpp
    src/config.h
    src/config.cpp
    src/hp_hid.h
    src/hp_hid.cpp
    src/glass_renderer.h
    src/glass_renderer.cpp
    src/tray_window.h
    src/tray_window.cpp
    ${GENERATED_SHADER_HEADERS}
)
target_include_directories(HpMouseBatteryGlass PRIVATE
    "${SHADER_GEN_DIR}"
)
target_compile_definitions(HpMouseBatteryGlass PRIVATE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    UNICODE
    _UNICODE
)
target_link_libraries(HpMouseBatteryGlass PRIVATE
    hidapi
    d3d11
    dxgi
    dcomp
    dwmapi
    avrt
    d2d1
    dwrite
    user32
    gdi32
    shell32
    advapi32
)
if(MSVC)
    target_compile_options(HpMouseBatteryGlass PRIVATE
        /W4
        /EHsc
        $<$<CONFIG:Release>:/O2 /Gy /Gw /GL>
    )
    target_link_options(HpMouseBatteryGlass PRIVATE
        $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF /INCREMENTAL:NO>
    )
endif()
