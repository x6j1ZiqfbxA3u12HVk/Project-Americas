# The translation and compile commands as a library: am-shaders' commands, and the game
# executable's --compile (shaders and pipelines in one program, d3d12x/compile.cpp).
add_library(am_shader_build STATIC lift_cmd.cpp survey.cpp translate_cmd.cpp)
target_include_directories(am_shader_build PUBLIC "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(am_shader_build PUBLIC am_shader am_core PRIVATE am_host)

add_executable(am-shaders main.cpp)
target_link_libraries(am-shaders PRIVATE am_shader_build am_shader am_host)
# DXC recurses deeply on the largest programs (2 MB of HLSL): every thread gets a 256 MiB
# stack reservation (address space; pages are committed only as used).
target_link_options(am-shaders PRIVATE /STACK:268435456)
