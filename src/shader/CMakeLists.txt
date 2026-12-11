add_library(am_shader STATIC console_program.cpp container.cpp dxil/bitcode.cpp dxil/dxil.cpp dxil/flatten.cpp dxil/hlsl.cpp dxil/ray_query.cpp dxil/walk_fit.cpp dxil/walk_run.cpp image_bindings.cpp lift.cpp lift_meta.cpp lift_ps.cpp lift_relayout.cpp lift_vs.cpp pack.cpp rdna2.cpp
            stage_io.cpp translate.cpp)
target_link_libraries(am_shader PUBLIC am_core am_formats)
