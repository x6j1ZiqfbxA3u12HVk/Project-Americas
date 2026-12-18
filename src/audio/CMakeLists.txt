# The console's audio units in software: the XAPU's Opus decoding (libopus, cached by sound) and rate converter, the XMA decoder and the
# XDSP's convolution. The HLE modules in src/runtime/hle drive them.
add_library(am_audio STATIC convolution.cpp opus_cache.cpp rate_converter.cpp xma.cpp)
target_link_libraries(am_audio PUBLIC am_core PRIVATE opus)
