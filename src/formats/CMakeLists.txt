add_library(am_formats STATIC bcpack.cpp inflate.cpp)
target_link_libraries(am_formats PUBLIC am_core PRIVATE libdeflate::libdeflate_static)
