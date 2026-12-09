cmake_minimum_required(VERSION 3.25)

# --- macOS platform defaults -----------------------------------------------
# Set these *before* the Max SDK is fetched: max-sdk-base caches a 10.11
# deployment target and x86_64, and a cached value is never overridden later.
# APPLE is not defined until project(), so key off the host system here.
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin")
    # On Apple Silicon the SDK's x86_64 default cannot link Homebrew's arm64
    # GStreamer. Default to the architecture the compiler runs as (arm64
    # natively, x86_64 under Rosetta). Pass
    # -DCMAKE_OSX_ARCHITECTURES="arm64;x86_64" for a universal build, which
    # requires universal GStreamer dylibs.
    if(NOT DEFINED CMAKE_OSX_ARCHITECTURES)
        execute_process(COMMAND uname -m
                        OUTPUT_VARIABLE _host_arch
                        OUTPUT_STRIP_TRAILING_WHITESPACE)
        if(_host_arch MATCHES "^(arm64|x86_64)$")
            set(CMAKE_OSX_ARCHITECTURES "${_host_arch}" CACHE STRING "Build architecture")
        endif()
    endif()
    # 11.0 is the arm64 floor and the first macOS with <filesystem>. The SDK's
    # 10.11 default makes libc++ mark std::filesystem unavailable.
    if(NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET)
        set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "Minimum macOS version")
    endif()
endif()

# --- Max SDK ---------------------------------------------------------------
# max-sdk-base provides the C74 headers, the Max import libraries for Windows
# and the CMake glue that turns a directory marked `max::external` into an
# .mxo (macOS) or .mxe64 (Windows). It ships the SDK libraries, so neither
# platform needs a local Max installation just to build.
include(FetchContent)
FetchContent_Declare(
    max-sdk-base
    GIT_REPOSITORY https://github.com/Cycling74/max-sdk-base.git
    GIT_TAG        c03a2922a2a8ff149165a1e2ea134e9321d6e202 # pinned, not main
)
FetchContent_MakeAvailable(max-sdk-base)

# Built externals go to <repo>/externals. That is the SDK's default for a
# top-level project (see Once.cmake); do not set C74_LIBRARY_OUTPUT_DIRECTORY
# here, as it would defeat -DMAX_SDK_PACKAGE_OUT_OF_TREE=ON.

option(RTPOPUS_BUNDLE_MACOS
       "Copy the GStreamer dylibs and plugin scanner into the macOS package" ON)
set(RTPOPUS_CODESIGN_IDENTITY "-"
    CACHE STRING
    "codesign identity for bundled macOS files ('-' signs ad-hoc)")

project(max-rtpopus LANGUAGES C CXX)

if(WIN32)
    # ext.h pulls in <windows.h>; keep its min/max macros out of the STL code.
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

# The SDK stages package-info.json / readme.md / license.md into the package
# tree when MAX_SDK_PACKAGE_OUT_OF_TREE is on. Ours is README.md, so copy it
# explicitly (the staging list matches case-sensitively on some filesystems).
if(MAX_SDK_PACKAGE_OUT_OF_TREE AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/README.md")
    file(COPY "${CMAKE_CURRENT_SOURCE_DIR}/README.md"
         DESTINATION "${CMAKE_BINARY_DIR}/package")
endif()

# --- GStreamer -------------------------------------------------------------
find_package(PkgConfig QUIET)
if(NOT PKG_CONFIG_FOUND)
    message(FATAL_ERROR
        "pkg-config was not found.\n"
        "  macOS:   brew install pkg-config\n"
        "  Windows: run CMake from an MSYS2 shell so pkg-config.exe is on PATH,\n"
        "           and point PKG_CONFIG_LIBDIR at GStreamer's MSVC .pc files.")
endif()
pkg_check_modules(GST REQUIRED IMPORTED_TARGET
    gstreamer-1.0 gstreamer-app-1.0)

add_subdirectory(source)

# Make the macOS build self-contained: copy the GStreamer dylib closure and the
# plugins into <package>/support and <package>/lib/gstreamer-1.0, rewrite the
# install names, and re-sign. The release zips are just this tree.
if(APPLE AND RTPOPUS_BUNDLE_MACOS)
    add_custom_target(rtpopus_bundle ALL
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tools/bundle_macos_deps.sh"
                --identity "${RTPOPUS_CODESIGN_IDENTITY}"
                "$<TARGET_BUNDLE_DIR:rtpopus.send_tilde>"
                "$<TARGET_BUNDLE_DIR:rtpopus.receive_tilde>"
        DEPENDS rtpopus.send_tilde rtpopus.receive_tilde
        COMMENT "Bundling GStreamer dylibs and plugins into the macOS package"
        VERBATIM)
endif()
