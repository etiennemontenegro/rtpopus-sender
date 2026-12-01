cmake_minimum_required(VERSION 3.25)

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

if(APPLE)
    # The SDK forces x86_64 when no architecture is given. On Apple Silicon that
    # cannot link Homebrew's arm64 GStreamer, so default to the architecture the
    # compiler is running as (arm64 natively, x86_64 under Rosetta). Pass
    # -DCMAKE_OSX_ARCHITECTURES="arm64;x86_64" for a universal build, which
    # requires universal GStreamer dylibs. Must be set before project().
    if(NOT DEFINED CMAKE_OSX_ARCHITECTURES)
        execute_process(COMMAND uname -m
                        OUTPUT_VARIABLE _host_arch
                        OUTPUT_STRIP_TRAILING_WHITESPACE)
        if(_host_arch MATCHES "^(arm64|x86_64)$")
            set(CMAKE_OSX_ARCHITECTURES "${_host_arch}" CACHE STRING "Build architecture")
        endif()
    endif()
    # 11.0 is the floor for arm64; Homebrew builds target much newer anyway,
    # so a lower value only produces deployment-target warnings.
    set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "Minimum macOS version")
endif()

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
