add_library(rtpopus_core STATIC rtpopus_core.cpp)
target_include_directories(rtpopus_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(rtpopus_core PUBLIC PkgConfig::GST)
set_target_properties(rtpopus_core PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON)
