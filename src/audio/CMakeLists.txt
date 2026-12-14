# The console's audio units in software: the XAPU's rate converter, the XMA decoder (and the
# XDSP's convolution as it comes). The HLE modules in src/runtime/hle drive them.
add_library(am_audio STATIC rate_converter.cpp xma.cpp)
target_link_libraries(am_audio PUBLIC am_core)
