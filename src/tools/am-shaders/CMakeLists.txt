# The translation and compile commands as a library: am-shaders' commands, and the game
# executable's --compile (shaders and pipelines in one program, d3d12x/compile.cpp).
add_library(am_shader_build STATIC lift_cmd.cpp pso_cmd.cpp survey.cpp translate_cmd.cpp)
target_include_directories(am_shader_build PUBLIC "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(am_shader_build PUBLIC am_shader am_core PRIVATE am_host d3d12 dxguid psapi)
# The moves the order search learned per program (cache/shaders/lift-moves.tsv, game data: not in the repository; scripts/order-search.py).
target_compile_definitions(am_shader_build PRIVATE AM_LIFT_MOVES_FILE="C:/Project Americas/cache/shaders/lift-moves.tsv"
  AM_LIFT_MS_UNREAD_FILE="C:/Project Americas/cache/shaders/lift-ms-unread.tsv")

add_executable(am-shaders main.cpp)
target_link_libraries(am-shaders PRIVATE am_shader_build am_shader am_host)
# DXC recurses deeply on the largest programs (2 MB of HLSL): every thread gets a 256 MiB
# stack reservation (address space; pages are committed only as used).
target_link_options(am-shaders PRIVATE /STACK:268435456)
