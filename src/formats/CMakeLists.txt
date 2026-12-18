add_library(am_formats STATIC bcpack.cpp inflate.cpp)
target_link_libraries(am_formats PUBLIC am_core PRIVATE libdeflate::libdeflate_static)
# This PC first (i7-7700K: AVX2, BMI1/2): the decoders bit-scan and shift without the run-time checks.
target_compile_options(am_formats PRIVATE /arch:AVX2)
