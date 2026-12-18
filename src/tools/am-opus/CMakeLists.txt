add_executable(am-opus main.cpp)
target_link_libraries(am-opus PRIVATE opus am_options)
