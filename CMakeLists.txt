cmake_minimum_required(VERSION 3.24)

project(PhotoStudioPlus
    VERSION 0.1.0
    DESCRIPTION "Photo Studio PLUS - VISE plugin"
    LANGUAGES CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Photo Studio PLUS builds only for Windows x64.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Static CRT: the .asi must not depend on a redistributable being installed.
if(NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

option(PSP_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ON)

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
include(ViseSdk)

configure_file(src/studio/version.hpp.in "${PROJECT_BINARY_DIR}/generated/studio/version.hpp" @ONLY)

add_library(photo_studio_plus MODULE
    src/plugin.cpp
    src/capture/dng.cpp
    src/capture/grab.cpp
    src/capture/shutter.cpp
    src/core/hooks.cpp
    src/core/image.cpp
    src/core/log.cpp
    src/core/memory.cpp
    src/core/restore.cpp
    src/game/camera.cpp
    src/game/photo_mode.cpp
    src/game/fade.cpp
    src/game/ped_probe.cpp
    src/game/pools.cpp
    src/input/pad.cpp
    src/input/pad_mask.cpp
    src/game/resolve.cpp
    src/game/timeflow.cpp
    src/game/upscaler.cpp
    src/game/follow.cpp
    src/game/text_label.cpp
    src/studio/menu.cpp
)

target_include_directories(photo_studio_plus PRIVATE
    "${PROJECT_SOURCE_DIR}/src"
    "${PROJECT_BINARY_DIR}/generated"
)

target_link_libraries(photo_studio_plus PRIVATE vise::sdk_cpp d3d11 dxgi windowscodecs runtimeobject)
target_compile_features(photo_studio_plus PRIVATE cxx_std_20)
target_compile_definitions(photo_studio_plus PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

if(MSVC)
    # Shared by cl.exe and clang-cl.
    target_compile_options(photo_studio_plus PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus /EHsc)
    if(PSP_WARNINGS_AS_ERRORS)
        target_compile_options(photo_studio_plus PRIVATE /WX)
    endif()
    # Keep a PDB for release builds too; crashes inside a detour are game crashes.
    target_compile_options(photo_studio_plus PRIVATE $<$<CONFIG:Release,RelWithDebInfo>:/Zi>)
    target_link_options(photo_studio_plus PRIVATE
        $<$<CONFIG:Release,RelWithDebInfo>:/DEBUG /INCREMENTAL:NO /OPT:REF /OPT:ICF>)
endif()

set_target_properties(photo_studio_plus PROPERTIES
    OUTPUT_NAME "PhotoStudioPlus"
    PREFIX ""
    SUFFIX ".asi"
    LIBRARY_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/modules"
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/modules"
)

install(TARGETS photo_studio_plus
    LIBRARY DESTINATION plugins
    RUNTIME DESTINATION plugins)
