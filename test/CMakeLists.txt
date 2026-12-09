cmake_minimum_required(VERSION 3.16)

# <filesystem> needs macOS 10.15+; use the same arm64 floor as the package.
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin" AND NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "Minimum macOS version")
endif()

project(rtpopus_test LANGUAGES CXX)

find_package(PkgConfig REQUIRED)
pkg_check_modules(GST REQUIRED IMPORTED_TARGET gstreamer-1.0 gstreamer-app-1.0)
find_package(Threads REQUIRED)

if(WIN32)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

set(CORE "${CMAKE_CURRENT_SOURCE_DIR}/../source/common/rtpopus_core.cpp")

foreach(t loopback_test lifecycle_test)
    add_executable(${t} ${t}.cpp "${CORE}")
    target_include_directories(${t} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../source/common")
    target_link_libraries(${t} PRIVATE PkgConfig::GST Threads::Threads)
    set_target_properties(${t} PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
endforeach()
