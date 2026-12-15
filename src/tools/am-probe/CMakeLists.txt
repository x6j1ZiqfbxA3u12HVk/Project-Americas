add_executable(am-probe main.cpp upload_tiles.cpp texel_uav.cpp discard_home.cpp)
target_link_libraries(am-probe PRIVATE am_host d3d12 dxgi d3dcompiler)
