# am-rmv: records a Radeon Memory Visualizer trace of a run (AMD's RadeonDeveloperPanelCLI under a
# pseudo console) and reads it: where the process's video memory is, by owner, usage and heap
# (docs/notes/memory-plan.md, step 3). Lab only: built on request (cmake --build --preset release
# --target am-rmv), never by a normal build, never used by the game. It builds RMV's own parser and
# backend (MIT, GPUOpen-Tools radeon_memory_visualizer) in place from AM_RMV_SOURCE; nothing of RMV
# is copied into the repository.

# The switches RMV's top-level CMakeLists sets for its parser and backend.
set(RDF_ENABLE_CXX_BINDINGS ON)
set(RDF_STATIC ON)
set(SYSTEM_INFO_BUILD_RDF_INTERFACES ON)
set(RDF_BUILD_TESTS OFF)
set(RDF_BUILD_TOOLS OFF)
set(RDF_BUILD_INSTALL OFF)

# RMV's parser and backend call this from RMV's cmake/dev_tools.cmake, which also turns their
# warnings into errors; for a library built as-is from its release, the standard is all that matters.
function(devtools_target_options name)
  set_target_properties(${name} PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
endfunction()

add_compile_definitions(JSON_SKIP_UNSUPPORTED_COMPILER_CHECK)
include_directories("${AM_RMV_SOURCE}/external" "${AM_RMV_SOURCE}/external/third_party")

add_subdirectory("${AM_RMV_SOURCE}/external/rdf" rmv-rdf EXCLUDE_FROM_ALL)
add_subdirectory("${AM_RMV_SOURCE}/external/system_info_utils" rmv-system-info EXCLUDE_FROM_ALL)
add_subdirectory("${AM_RMV_SOURCE}/source/parser" rmv-parser EXCLUDE_FROM_ALL)
add_subdirectory("${AM_RMV_SOURCE}/source/backend" rmv-backend EXCLUDE_FROM_ALL)

add_executable(am-rmv EXCLUDE_FROM_ALL main.cpp record.cpp report.cpp)
target_include_directories(am-rmv SYSTEM PRIVATE
  "${AM_RMV_SOURCE}/source/backend" "${AM_RMV_SOURCE}/source/parser")
target_link_libraries(am-rmv PRIVATE am_options RmvBackend RmvParser rdf system_info)
