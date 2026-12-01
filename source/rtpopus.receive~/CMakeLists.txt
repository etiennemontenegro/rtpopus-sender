set_property(DIRECTORY PROPERTY max::external YES)
set_property(DIRECTORY PROPERTY max::glob ON)
project(rtpopus_receive_tilde)
target_link_libraries(rtpopus_receive_tilde PRIVATE rtpopus_core)
# The Max SDK API is cast-based; silence the unavoidable (method) warnings.
target_compile_options(${PROJECT_NAME} PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wno-cast-function-type>)
