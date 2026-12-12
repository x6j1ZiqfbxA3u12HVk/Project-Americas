add_executable(am-probe main.cpp upload_tiles.cpp)
target_link_libraries(am-probe PRIVATE am_host d3d12 dxgi)
