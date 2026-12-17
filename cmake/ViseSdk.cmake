# Resolves the VISE C/C++ SDK as the imported targets vise::sdk and vise::sdk_cpp.
#
# Lookup order:
#   1. An already-defined vise::sdk_cpp target (parent project).
#   2. find_package(VISE) - honours VISE_DIR / CMAKE_PREFIX_PATH, and the local
#      package that scripts/bootstrap-vise-sdk.ps1 installs into .deps/vise-sdk.
#   3. VISE_SDK_INCLUDE_DIR - a raw sdk/include folder (header-only fallback).

set(VISE_SDK_INCLUDE_DIR "" CACHE PATH
    "Optional VISE sdk/include folder, used when no installed VISE CMake package is found")

if(NOT TARGET vise::sdk_cpp)
    find_package(VISE 0.1 CONFIG QUIET
        HINTS "${PROJECT_SOURCE_DIR}/.deps/vise-sdk")
endif()

if(TARGET vise::sdk_cpp)
    message(STATUS "VISE SDK: package ${VISE_VERSION} (${VISE_DIR})")
else()
    if(NOT EXISTS "${VISE_SDK_INCLUDE_DIR}/vise.hpp")
        message(FATAL_ERROR
            "VISE SDK not found.\n"
            "Run scripts/bootstrap-vise-sdk.ps1 -ViseSource <VISE source tree>, or configure with\n"
            "-DCMAKE_PREFIX_PATH=<installed VISE SDK> or -DVISE_SDK_INCLUDE_DIR=<VISE sdk/include>.")
    endif()
    add_library(psp_vise_sdk INTERFACE)
    target_include_directories(psp_vise_sdk INTERFACE "${VISE_SDK_INCLUDE_DIR}")
    add_library(vise::sdk ALIAS psp_vise_sdk)
    add_library(psp_vise_sdk_cpp INTERFACE)
    target_link_libraries(psp_vise_sdk_cpp INTERFACE psp_vise_sdk)
    target_compile_features(psp_vise_sdk_cpp INTERFACE cxx_std_20)
    add_library(vise::sdk_cpp ALIAS psp_vise_sdk_cpp)
    message(STATUS "VISE SDK: headers from ${VISE_SDK_INCLUDE_DIR}")
endif()
