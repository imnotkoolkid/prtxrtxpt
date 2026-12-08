cmake_minimum_required(VERSION 3.24)
project(prtxrtxpt VERSION 1.0.1 LANGUAGES CXX RC)

if(NOT WIN32 OR NOT MSVC)
  message(FATAL_ERROR "Use Visual Studio with the Windows SDK and C++/WinRT headers.")
endif()

find_package(Vulkan 1.3 REQUIRED COMPONENTS glslc)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(PRTX_SHARC_SDK "${CMAKE_CURRENT_BINARY_DIR}/nvidia-sharc" CACHE PATH "NVIDIA SHaRC checkout")
set(PRTX_DLSS_SDK "${CMAKE_CURRENT_BINARY_DIR}/nvidia-dlss" CACHE PATH "NVIDIA DLSS SDK checkout")
set(PRTX_RTXDI_SDK "${CMAKE_CURRENT_BINARY_DIR}/nvidia-rtxdi" CACHE PATH "NVIDIA RTXDI Library checkout")
option(PRTX_NVIDIA_SDKS "Build NVIDIA DLSS, RTXDI and SHaRC" ON)
if(PRTX_NVIDIA_SDKS)
  function(fetch_nvidia_sdk path repository revision marker)
    if(EXISTS "${path}/${marker}")
      return()
    endif()
    find_package(Git REQUIRED)
    file(MAKE_DIRECTORY "${path}")
    function(sdk_git)
      execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${path}" ${ARGV} COMMAND_ERROR_IS_FATAL ANY)
    endfunction()
    sdk_git(init)
    sdk_git(config remote.origin.url "https://github.com/${repository}.git")
    sdk_git(config remote.origin.promisor true)
    sdk_git(config remote.origin.partialclonefilter blob:none)
    sdk_git(sparse-checkout set --no-cone ${ARGN})
    sdk_git(fetch --depth=1 --filter=blob:none origin "${revision}")
    sdk_git(checkout --detach FETCH_HEAD)
  endfunction()
  fetch_nvidia_sdk("${PRTX_RTXDI_SDK}" NVIDIA-RTX/RTXDI-Library b67f61cd0bfa6792acbf5429bb29a68ee5cdd808
    Include/Rtxdi/DI/Reservoir.hlsli "/Include/" "/LICENSE*")
  set(di_flags "-I${PRTX_RTXDI_SDK}/Include" "-DPRTX_RTXDI=1")
  set(di_headers "${PRTX_RTXDI_SDK}/Include/Rtxdi/DI/Reservoir.hlsli"
    "${PRTX_RTXDI_SDK}/Include/Rtxdi/RtxdiParameters.h" "${PRTX_RTXDI_SDK}/Include/Rtxdi/RtxdiTypes.h")
  fetch_nvidia_sdk("${PRTX_SHARC_SDK}" NVIDIA-RTX/SHARC 4e21b585c33c83d723ca9a1e11bbb1090d145793
    include/SharcCommon.h "/include/" "/License.md")
  fetch_nvidia_sdk("${PRTX_DLSS_SDK}" NVIDIA/DLSS 9981c6350dc58c0ce21f024fd65e31e851c31689
    lib/Windows_x86_64/rel/nvngx_dlssd.dll "/include/" "/lib/Windows_x86_64/khr/x64/"
    "/lib/Windows_x86_64/rel/nvngx_dlssd.dll" "/LICENSE*")
endif()
# ---------- shaders ----------------------------------------------------------
set(shader_headers)
file(GLOB shader_includes CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/*.glsl")
foreach(stage map.vert map.frag trace.comp reconstruct.comp filter.comp present.vert present.frag)
  set(output "${CMAKE_CURRENT_BINARY_DIR}/${stage}.inc")
  add_custom_command(
    OUTPUT "${output}"
    COMMAND Vulkan::glslc --target-env=vulkan1.3 --target-spv=spv1.5 -O -mfmt=c ${di_flags} "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${stage}" -o "${output}"
    DEPENDS "shaders/${stage}" ${di_headers} ${shader_includes}
    VERBATIM)
  list(APPEND shader_headers "${output}")
endforeach()

if(PRTX_NVIDIA_SDKS AND EXISTS "${PRTX_SHARC_SDK}/include/SharcCommon.h")
  file(GLOB cache_headers CONFIGURE_DEPENDS "${PRTX_SHARC_SDK}/include/*.h")
  foreach(kind update resolve query)
    set(stage trace.comp)
    if(kind STREQUAL resolve)
      set(stage cache_resolve.comp)
    endif()
    string(TOUPPER "${kind}" mode)
    set(output "${CMAKE_CURRENT_BINARY_DIR}/cache_${kind}.inc")
    add_custom_command(OUTPUT "${output}"
      COMMAND Vulkan::glslc --target-env=vulkan1.3 --target-spv=spv1.5 -O -mfmt=c ${di_flags}
        "-DSHARC_${mode}=1" "-I${PRTX_SHARC_SDK}/include" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${stage}" -o "${output}"
      DEPENDS "shaders/${stage}" ${di_headers} ${shader_includes} ${cache_headers} VERBATIM)
    list(APPEND shader_headers "${output}")
  endforeach()
endif()

# ---------- libraries --------------------------------------------------------
add_library(map_core OBJECT
  src/world/map.cpp
  src/world/mesh.cpp
  src/world/trace_scene.cpp
)
target_include_directories(map_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(map_core PUBLIC cxx_std_20)
target_compile_definitions(map_core PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_link_libraries(map_core PUBLIC windowsapp)

add_library(trace_renderer STATIC src/renderer/dlss.cpp src/renderer/trace.cpp ${shader_headers})
target_include_directories(trace_renderer PUBLIC "${CMAKE_CURRENT_BINARY_DIR}")
if(cache_headers)
  target_compile_definitions(trace_renderer PRIVATE PRTX_SHARC)
endif()
target_link_libraries(trace_renderer PUBLIC map_core Vulkan::Vulkan)
target_compile_definitions(trace_renderer PUBLIC VK_USE_PLATFORM_WIN32_KHR)

set(ngx_lib "${PRTX_DLSS_SDK}/lib/Windows_x86_64/khr/x64/nvsdk_ngx_khr_s")
if(PRTX_NVIDIA_SDKS AND EXISTS "${ngx_lib}.lib")
  target_compile_definitions(trace_renderer PUBLIC PRTX_DLSS PRTX_RTXDI)
  target_include_directories(trace_renderer PUBLIC "${PRTX_DLSS_SDK}/include")
  target_link_libraries(trace_renderer PUBLIC optimized "${ngx_lib}.lib" debug "${ngx_lib}_dbg.lib")
endif()

# ---------- Discord Rich Presence config -------------------------------------
set(PRTX_DISCORD_APP_ID "" CACHE STRING "Discord Application ID for Rich Presence")
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/src/app/discord_config.hpp.in"
  "${CMAKE_CURRENT_BINARY_DIR}/discord_config.hpp"
  @ONLY)

# ---------- executable -------------------------------------------------------
add_executable(prtxrtxpt WIN32
  src/app/main.cpp
  src/app/discord_rpc.cpp
  src/app/viewer.rc
  src/renderer/renderer.cpp
  src/app/settings_window.cpp
)
target_include_directories(prtxrtxpt PRIVATE
  "${CMAKE_CURRENT_BINARY_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_link_libraries(prtxrtxpt PRIVATE trace_renderer comctl32 comdlg32)

if(PRTX_NVIDIA_SDKS AND EXISTS "${ngx_lib}.lib")
  add_custom_command(TARGET prtxrtxpt POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${PRTX_DLSS_SDK}/lib/Windows_x86_64/rel/nvngx_dlssd.dll" "$<TARGET_FILE_DIR:prtxrtxpt>" VERBATIM)
endif()
