# americas.exe: TLS slot 0 for the title's executable, a TLS callback, and nothing else.
add_executable(americas main.cpp)
target_include_directories(americas PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(americas PRIVATE am_options)
# A large main-thread stack: the title runs on it. A base far from 0x140000000, where title
# executables want to be mapped.
target_link_options(americas PRIVATE /STACK:16777216 /BASE:0x7FF700000000)
add_dependencies(americas americas_rt)
# The Agility SDK's runtime beside it, where its D3D12SDKPath export points.
add_custom_command(TARGET americas POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:americas>/D3D12"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${AM_AGILITY_BIN}/D3D12Core.dll" "${AM_AGILITY_BIN}/d3d12SDKLayers.dll"
          "$<TARGET_FILE_DIR:americas>/D3D12")
