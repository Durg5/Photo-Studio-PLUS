cmake_minimum_required(VERSION 3.24)

project(PhotoStudioPlus
    VERSION 0.4.49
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
    src/core/ini.cpp
    src/core/log.cpp
    src/core/memory.cpp
    src/core/restore.cpp
    src/core/settings.cpp
    src/core/trace.cpp
    src/game/camera.cpp
    src/game/photo_mode.cpp
    src/game/exposure.cpp
    src/game/fade.cpp
    src/game/lens_range.cpp
    src/game/look.cpp
    src/game/notice.cpp
    src/game/ped_probe.cpp
    src/game/pools.cpp
    src/input/game_pad.cpp
    src/input/mouse_hold.cpp
    src/input/pad.cpp
    src/input/pad_mask.cpp
    src/game/resolve.cpp
    src/game/tele_stream.cpp
    src/game/timeflow.cpp
    src/game/unlock.cpp
    src/game/upscaler.cpp
    src/game/follow.cpp
    src/game/text_label.cpp
    src/studio/menu.cpp
    src/studio/overlay.cpp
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
    # The plugin must not carry the folder it was built in: file names are stored relative to
    # the repository, and the PDB by name only.
    file(TO_NATIVE_PATH "${PROJECT_SOURCE_DIR}" PSP_NATIVE_SOURCE_DIR)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        target_compile_options(photo_studio_plus PRIVATE
            "/clang:-fmacro-prefix-map=${PSP_NATIVE_SOURCE_DIR}=."
            "/clang:-fmacro-prefix-map=${PROJECT_SOURCE_DIR}=.")
    else()
        target_compile_options(photo_studio_plus PRIVATE "/d1trimfile:${PSP_NATIVE_SOURCE_DIR}")
    endif()
    target_link_options(photo_studio_plus PRIVATE "/PDBALTPATH:PhotoStudioPlus.pdb")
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
