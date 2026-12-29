cmake_minimum_required(VERSION 3.16)
project(trail LANGUAGES CXX)

# Locate fxc.exe from the installed Windows SDK to precompile HLSL at build time
# (zero runtime d3dcompiler dependency and zero startup stall).
file(GLOB WIN_KIT_BIN_DIRS "C:/Program Files (x86)/Windows Kits/10/bin/*/x64")
list(SORT WIN_KIT_BIN_DIRS ORDER DESCENDING)
find_program(FXC_EXECUTABLE fxc.exe HINTS ${WIN_KIT_BIN_DIRS} REQUIRED)
message(STATUS "Using FXC shader compiler: ${FXC_EXECUTABLE}")

set(SHADER_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${SHADER_GEN_DIR}")

function(add_hlsl_shader TARGET_VAR HLSL_FILE PROFILE ENTRY VAR_NAME OUT_HEADER)
  get_filename_component(HLSL_ABS "${CMAKE_CURRENT_SOURCE_DIR}/${HLSL_FILE}" ABSOLUTE)
  set(OUT_PATH "${SHADER_GEN_DIR}/${OUT_HEADER}")
  add_custom_command(
    OUTPUT "${OUT_PATH}"
    COMMAND "${FXC_EXECUTABLE}" /nologo /T ${PROFILE} /O3 /E ${ENTRY}
            /Fh "${OUT_PATH}" /Vn ${VAR_NAME} "${HLSL_ABS}"
    DEPENDS "${HLSL_ABS}"
    COMMENT "Compiling HLSL ${HLSL_FILE} (${PROFILE}:${ENTRY})"
    VERBATIM
  )
  list(APPEND ${TARGET_VAR} "${OUT_PATH}")
  set(${TARGET_VAR} "${${TARGET_VAR}}" PARENT_SCOPE)
endfunction()

set(GENERATED_SHADER_HEADERS "")
add_hlsl_shader(GENERATED_SHADER_HEADERS "src/shaders/blur_gather_vs.hlsl" "vs_5_0" "main" "g_blurGatherVS" "blur_gather_vs.h")
add_hlsl_shader(GENERATED_SHADER_HEADERS "src/shaders/blur_gather_ps.hlsl" "ps_5_0" "main" "g_blurGatherPS" "blur_gather_ps.h")

add_executable(trail WIN32
  src/main.cpp
  src/config.cpp
  src/cursor_hider.cpp
  src/cursor_texture.cpp
  src/diag.cpp
  src/frame_guard.cpp
  src/motion_blur_math.cpp
  src/overlay_renderer.cpp
  src/blur_renderer.cpp
  src/tray_icon.cpp
  ${GENERATED_SHADER_HEADERS}
)

target_include_directories(trail PRIVATE "${SHADER_GEN_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(trail PRIVATE cxx_std_17)
# 最低支持 Windows 11 21H2（NTDDI_WIN10_CO = 0x0A00000B，启用 DirectComposition 帧统计 API）。
# NOMINMAX：windows.h 默认把 min/max 定义成宏，会和 <algorithm> 的 std::min/std::max 打架。
target_compile_definitions(trail PRIVATE
  WINVER=0x0A00
  _WIN32_WINNT=0x0A00
  NTDDI_VERSION=0x0A00000B
  NOMINMAX
)

if(MSVC)
  target_compile_options(trail PRIVATE /utf-8 /W4 /EHsc /permissive-)
  target_compile_options(trail PRIVATE $<$<CONFIG:Release>:/O2>)
else()
  target_compile_options(trail PRIVATE -Wall -Wextra)
  target_compile_options(trail PRIVATE $<$<CONFIG:Release>:-O3>)
endif()

target_link_libraries(trail PRIVATE d3d11 dxgi dcomp shcore wtsapi32 shell32 gdi32 advapi32)
