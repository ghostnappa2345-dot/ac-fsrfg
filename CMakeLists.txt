# ac-fsrfg is a fork of ac-dlssg by flopsy2iqq (GPL-3.0): https://github.com/flopsy2iqq/ac-dlssg
cmake_minimum_required(VERSION 3.24)
project(ac_fsrfg VERSION 0.2.6 LANGUAGES CXX)

# ac-fsrfg: AMD FSR frame generation for Assetto Corsa (DX11 + Custom Shaders Patch).
# A port of ac-dlssg 1.3.0 by flopsy2iqq (GPL-3.0): the DX11 -> DX12 bridge is kept, the NVIDIA
# Streamline/DLSS-G runtime is replaced by AMD FidelityFX Frame Generation (FFX API).
#
# MSVC 2022 build (x64):
#   cmake -S . -B build -A x64
#   cmake --build build --config Release
# The DLL is build/Release/ac-fsrfg.dll. The Windows 10/11 SDK's fxc.exe compiles the depth-blit shader;
# without it the same HLSL is compiled at start-up by the system's d3dcompiler_47.dll.
# The AMD DLLs (amd_fidelityfx_loader_dx12.dll, amd_fidelityfx_framegeneration_dx12.dll) are loaded at
# run time from <game>\ac-fsrfg\amd; they are never linked. Get them from the FidelityFX SDK v2.x release.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static CRT: with ReShade's ProxyLibrary set, a DLL that fails to load crashes the game at start, so the
# bridge must not depend on the VC++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_compile_options(/W4 /permissive- /utf-8 /EHsc)
add_compile_options(/external:anglebrackets /external:W0)
add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE ACDB_VERSION="${PROJECT_VERSION}")

# AMD FidelityFX API headers (MIT), kept in deps/ffx.
set(ACDB_FFX_INCLUDES "${CMAKE_SOURCE_DIR}/deps/ffx/api/include"
                      "${CMAKE_SOURCE_DIR}/deps/ffx/framegeneration/include"
                      "${CMAKE_SOURCE_DIR}/deps/xess/include")  # Intel XeSS public headers (MIT)
foreach(h api/include/ffx_api.h api/include/dx12/ffx_api_dx12.h
          framegeneration/include/ffx_framegeneration.h)
    if(NOT EXISTS "${CMAKE_SOURCE_DIR}/deps/ffx/${h}")
        message(FATAL_ERROR "Missing deps/ffx/${h}: copy the FidelityFX SDK headers (api, framegeneration) into deps/ffx.")
    endif()
endforeach()

# The depth-blit compute shader.
set(ACDB_PF86 "ProgramFiles(x86)")
set(ACDB_KITS_BIN "$ENV{${ACDB_PF86}}/Windows Kits/10/bin")
set(ACDB_FXC_HINTS)
if(CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION)
    list(APPEND ACDB_FXC_HINTS "${ACDB_KITS_BIN}/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/x64")
endif()
file(GLOB ACDB_KITS_VERSIONS LIST_DIRECTORIES true "${ACDB_KITS_BIN}/10.*")
list(SORT ACDB_KITS_VERSIONS COMPARE NATURAL ORDER DESCENDING)
foreach(v ${ACDB_KITS_VERSIONS})
    list(APPEND ACDB_FXC_HINTS "${v}/x64")
endforeach()
find_program(ACDB_FXC fxc HINTS ${ACDB_FXC_HINTS})
set(ACDB_SHADER_OUT "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(ACDB_SHADER_HEADERS)
if(ACDB_FXC)
    add_custom_command(
        OUTPUT "${ACDB_SHADER_OUT}/depth_blit_cs.h"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${ACDB_SHADER_OUT}"
        COMMAND "${ACDB_FXC}" /nologo /T cs_5_0 /E main /O3 /WX /Qstrip_reflect /Qstrip_debug
                /Vn kDepthBlitCs /Fh "${ACDB_SHADER_OUT}/depth_blit_cs.h" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/depth_blit.hlsl"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/depth_blit.hlsl"
        COMMENT "fxc cs_5_0 shaders/depth_blit.hlsl"
        VERBATIM)
    list(APPEND ACDB_SHADER_HEADERS "${ACDB_SHADER_OUT}/depth_blit_cs.h")
else()
    message(STATUS "fxc.exe not found: the depth blit shader is compiled at run time (d3dcompiler_47.dll)")
    add_compile_definitions(ACDB_RUNTIME_SHADER=1)
endif()

add_library(ac-fsrfg SHARED
    src/dllmain.cpp
    src/dxgi_exports.cpp
    src/exports.def
    src/log.cpp
    src/ini.cpp
    src/config.cpp
    src/compat.cpp
    src/gpu_info.cpp
    src/adapter_caps.cpp
    src/module_version.cpp
    src/present_flags.cpp
    src/latency_semaphore.cpp
    src/internal_call.cpp
    src/system_dxgi.cpp
    src/bootstrap.cpp
    src/vtable_patch.cpp
    src/inline_hook.cpp
    src/ngx_hook.cpp
    src/factory_hook.cpp
    src/hidden_chain.cpp
    src/fence_pair.cpp
    src/stall_watchdog.cpp
    src/gpu_timers.cpp
    src/ffx_runtime.cpp
    src/xefg_runtime.cpp
    src/xefg_unlock.cpp
    src/d3d12_presenter.cpp
    src/proxy_swapchain.cpp
    src/camera_channel.cpp
    src/frame_constants.cpp
    src/capture_slots.cpp
    src/fg_policy.cpp
    src/capture_coordinator.cpp
    src/panel_status.cpp
    src/panel_control.cpp
    src/diag_util.cpp
    src/triple_diag.cpp
    ${ACDB_SHADER_HEADERS}
)
target_include_directories(ac-fsrfg PRIVATE src "${ACDB_SHADER_OUT}")
target_include_directories(ac-fsrfg SYSTEM PRIVATE ${ACDB_FFX_INCLUDES})
target_compile_definitions(ac-fsrfg PRIVATE ACDB_FFX_API=1 _WINDOWS)
# Imports: kernel32, user32, advapi32, shell32, ole32 only. d3d11, d3d12, dxgi, d3dcompiler and the AMD
# DLLs are resolved at run time, so the DLL loads even where a graphics DLL would fail.
target_link_libraries(ac-fsrfg PRIVATE advapi32 shell32 ole32 user32)
