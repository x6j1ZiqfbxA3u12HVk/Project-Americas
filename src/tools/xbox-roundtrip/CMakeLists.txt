# The console compiler's round trip (lab only, user 2026-12-04; docs/notes/decompile.md): built only
# on request (cmake --build --preset release --target xbox-roundtrip), never by a normal build and
# never used by the game. It compiles against the GDK's PC-side Direct3D 12.x headers in place
# (nothing of the GDK is copied into the repository).
add_executable(xbox-roundtrip EXCLUDE_FROM_ALL main.cpp)
target_include_directories(xbox-roundtrip SYSTEM PRIVATE "${AM_GDKX_DEVPC}/include/devpctools/gen9")
target_link_libraries(xbox-roundtrip PRIVATE "${AM_GDKX_DEVPC}/lib/devpctools/gen9/d3d12_xs.lib" delayimp)
target_link_options(xbox-roundtrip PRIVATE /DELAYLOAD:d3d12_xs.dll)
cmake_path(NATIVE_PATH AM_GDKX_DEVPC gdk_native)
string(REPLACE "\\" "\\\\" gdk_native "${gdk_native}")
target_compile_definitions(xbox-roundtrip PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX
  "AM_GDKX_DEVPC_BIN=L\"${gdk_native}\\\\bin\\\\devpctools\\\\gen9\"")
target_compile_options(xbox-roundtrip PRIVATE /W3 /permissive- /utf-8 /EHsc)
