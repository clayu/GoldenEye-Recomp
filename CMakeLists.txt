
# ge - ReXGlue Recompiled Project
#
# This file is yours to edit. 'rexglue migrate' will NOT overwrite it.
# SDK boilerplate lives in generated/rexglue.cmake.

cmake_minimum_required(VERSION 3.25)
project(ge LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(generated/rexglue.cmake)

# Sources
set(GE_SOURCES
    src/main.cpp
    src/ge_hooks.cpp
    src/ge_menu.cpp
    src/ge_postfx.cpp
    src/ge_username.cpp
    src/ge_ce_patches.cpp
)

# OpenXR headset output. Linux uses the system OpenXR loader (openxr-devel)
# and is built only when it is found. Windows has no system package, so the
# Khronos OpenXR SDK's loader is downloaded and built (pinned release).
find_package(OpenXR CONFIG QUIET)
if(WIN32 AND NOT OpenXR_FOUND AND NOT GE_NO_VR)
    include(FetchContent)
    set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(BUILD_CONFORMANCE_TESTS OFF CACHE BOOL "" FORCE)
    set(BUILD_API_LAYERS OFF CACHE BOOL "" FORCE)
    set(BUILD_SDK_TESTS OFF CACHE BOOL "" FORCE)
    set(DYNAMIC_LOADER ON CACHE BOOL "" FORCE)
    FetchContent_Declare(openxr_sdk
        URL https://github.com/KhronosGroup/OpenXR-SDK/archive/refs/tags/release-1.1.65.tar.gz
        URL_HASH SHA256=27aa797baf680c5f836b6138e78e59e2f72d6becfef6d4587ed9a57756d6d3b3)
    FetchContent_MakeAvailable(openxr_sdk)
    # The loader adds its export list (.def) only for MSVC itself; with Clang's
    # GNU-style driver the DLL would export nothing. Add it here.
    if(TARGET openxr_loader AND NOT MSVC)
        target_link_options(openxr_loader PRIVATE
            "LINKER:/DEF:${openxr_sdk_SOURCE_DIR}/src/loader/openxr-loader.def")
    endif()
    if(TARGET OpenXR::openxr_loader)
        set(OpenXR_FOUND TRUE)
    endif()
endif()
if(OpenXR_FOUND AND (UNIX OR WIN32))
    list(APPEND GE_SOURCES src/ge_vr.cpp)
endif()

if(WIN32)
    # Embed the application icon (GoldenEye.rc -> "MAINICON"). Use LLVM's resource
    # compiler since the toolchain is clang/lld (MSVC rc.exe may not be on PATH).
    if(NOT CMAKE_RC_COMPILER)
        set(CMAKE_RC_COMPILER "llvm-rc")
    endif()
    enable_language(RC)
    add_executable(ge WIN32 ${GE_SOURCES} GoldenEye.rc)
else()
    add_executable(ge ${GE_SOURCES})
endif()

# Output a GoldenEye.exe (the in-Explorer/process name), independent of the
# internal target/app name "ge" (which still drives ge.toml / the user data dir).
set_target_properties(ge PROPERTIES OUTPUT_NAME "GoldenEye")

rexglue_setup_target(ge)

if(OpenXR_FOUND AND (UNIX OR WIN32))
    target_compile_definitions(ge PRIVATE GE_HAVE_VR=1)
    target_link_libraries(ge PRIVATE OpenXR::openxr_loader ${CMAKE_DL_LIBS})
    if(WIN32 AND TARGET openxr_loader)
        # The downloaded loader is a DLL: put it next to GoldenEye.exe.
        add_custom_command(TARGET ge POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:openxr_loader> $<TARGET_FILE_DIR:ge>)
    endif()
endif()

# When building against the SDK source tree (REXSDK_DIR), ImGui's headers and
# the generated version header are not exported by the SDK targets, so add them here.
if(REXSDK_DIR)
    target_include_directories(ge PRIVATE
        "${REXSDK_DIR}/thirdparty/imgui"
        "${REXSDK_DIR}/thirdparty/renderdoc"
        "${REXSDK_DIR}/thirdparty/vulkan-headers/include"
        "${CMAKE_CURRENT_BINARY_DIR}/rexglue-sdk/include")  # generated rex/version.h
    if(UNIX)
        # The source-tree SDK writes its shared libraries to its own out/ folder.
        set_target_properties(ge PROPERTIES
            INSTALL_RPATH "$ORIGIN;${REXSDK_DIR}/out/linux-amd64")
    endif()
endif()
