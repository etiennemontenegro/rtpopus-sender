set_property(DIRECTORY PROPERTY max::external YES)
set_property(DIRECTORY PROPERTY max::glob ON)
# The SDK derives the output name from PROJECT_NAME by mapping the _tilde suffix
# back to ~, so the dot is what makes the external load as rtpopus.receive~.
project(rtpopus.receive_tilde)
target_link_libraries(${PROJECT_NAME} PRIVATE rtpopus_core)
# The Max SDK API is cast-based; silence the unavoidable (method) warnings.
target_compile_options(${PROJECT_NAME} PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wno-cast-function-type>)
