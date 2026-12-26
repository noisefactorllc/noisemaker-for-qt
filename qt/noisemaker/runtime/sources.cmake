# Renderer track (T3-T6) owns this file. Explicit list (not a glob) so
# additions are a deliberate, reviewable edit — T5/T6 append to this list
# (e.g. agents.{h,cpp}, pingpong.{h,cpp}) without touching qt/CMakeLists.txt.
# Paths are CMAKE_CURRENT_LIST_DIR-relative (this file's own directory), not
# CMAKE_CURRENT_SOURCE_DIR-relative, so they resolve correctly regardless of
# where the top-level CMakeLists.txt include()s this file from.
set(NM_RUNTIME_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/graph.h
    ${CMAKE_CURRENT_LIST_DIR}/graph.cpp
    ${CMAKE_CURRENT_LIST_DIR}/graph_resources.h
    ${CMAKE_CURRENT_LIST_DIR}/diagnostics.h
    ${CMAKE_CURRENT_LIST_DIR}/diagnostics.cpp
    ${CMAKE_CURRENT_LIST_DIR}/shader_assembly.h
    ${CMAKE_CURRENT_LIST_DIR}/shader_assembly.cpp
    ${CMAKE_CURRENT_LIST_DIR}/surface.h
    ${CMAKE_CURRENT_LIST_DIR}/surface.cpp
    ${CMAKE_CURRENT_LIST_DIR}/device_limits.h
    ${CMAKE_CURRENT_LIST_DIR}/device_limits.cpp
    ${CMAKE_CURRENT_LIST_DIR}/simulation_clock.h
    ${CMAKE_CURRENT_LIST_DIR}/pingpong.h
    ${CMAKE_CURRENT_LIST_DIR}/pingpong.cpp
    ${CMAKE_CURRENT_LIST_DIR}/agents.h
    ${CMAKE_CURRENT_LIST_DIR}/agents.cpp
    ${CMAKE_CURRENT_LIST_DIR}/output_sink.h
    ${CMAKE_CURRENT_LIST_DIR}/output_sink.cpp
    ${CMAKE_CURRENT_LIST_DIR}/frame_export.h
    ${CMAKE_CURRENT_LIST_DIR}/frame_export.cpp
    ${CMAKE_CURRENT_LIST_DIR}/obj_parser.h
    ${CMAKE_CURRENT_LIST_DIR}/obj_parser.cpp
    ${CMAKE_CURRENT_LIST_DIR}/backend.h
    ${CMAKE_CURRENT_LIST_DIR}/backend.cpp
    ${CMAKE_CURRENT_LIST_DIR}/png_io.h
    ${CMAKE_CURRENT_LIST_DIR}/png_io.cpp
    ${CMAKE_CURRENT_LIST_DIR}/parameters.h
    ${CMAKE_CURRENT_LIST_DIR}/parameters.cpp
    ${CMAKE_CURRENT_LIST_DIR}/midi_state.h
    ${CMAKE_CURRENT_LIST_DIR}/midi_state.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio_analyzer.h
    ${CMAKE_CURRENT_LIST_DIR}/audio_analyzer.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio_state.h
    ${CMAKE_CURRENT_LIST_DIR}/audio_state.cpp
    ${CMAKE_CURRENT_LIST_DIR}/text_texture.h
    ${CMAKE_CURRENT_LIST_DIR}/text_texture.cpp
    ${CMAKE_CURRENT_LIST_DIR}/stroke_canvas.h
    ${CMAKE_CURRENT_LIST_DIR}/stroke_canvas.cpp
    ${CMAKE_CURRENT_LIST_DIR}/stroke_raster.h
    ${CMAKE_CURRENT_LIST_DIR}/stroke_fill.cpp
    ${CMAKE_CURRENT_LIST_DIR}/worm_tracer.h
    ${CMAKE_CURRENT_LIST_DIR}/worm_tracer.cpp
    ${CMAKE_CURRENT_LIST_DIR}/async_overlay.h
    ${CMAKE_CURRENT_LIST_DIR}/async_overlay.cpp
)
