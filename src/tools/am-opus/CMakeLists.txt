add_executable(am-opus main.cpp)
target_link_libraries(am-opus PRIVATE am_audio opus am_options)
