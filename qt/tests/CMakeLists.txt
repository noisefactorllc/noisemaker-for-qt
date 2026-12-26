# Plain executables, no test framework dependency (T3 brief Step 2:
# "QtTest or plain `assert` main -- keep it dependency-free"). Each links
# the noisemaker-qt static library and registers as its own ctest case, so
# `ctest --test-dir qt/build` reports both by name.
add_executable(test_shader_assembly test_shader_assembly.cpp)
target_link_libraries(test_shader_assembly PRIVATE noisemaker-qt Qt6::Core)
add_test(NAME test_shader_assembly COMMAND test_shader_assembly)

add_executable(test_graph_load test_graph_load.cpp)
target_link_libraries(test_graph_load PRIVATE noisemaker-qt Qt6::Core)
add_test(NAME test_graph_load COMMAND test_graph_load)

add_executable(test_graph_resources test_graph_resources.cpp)
target_link_libraries(test_graph_resources PRIVATE noisemaker-qt Qt6::Core)
add_test(NAME test_graph_resources COMMAND test_graph_resources)

add_executable(test_surface_diagnostics test_surface_diagnostics.cpp)
target_link_libraries(test_surface_diagnostics PRIVATE noisemaker-qt Qt6::Core)
add_test(NAME test_surface_diagnostics COMMAND test_surface_diagnostics)

add_executable(test_device_limits test_device_limits.cpp)
target_link_libraries(test_device_limits PRIVATE noisemaker-qt Qt6::Core Qt6::Gui Qt6::OpenGL)
add_test(NAME test_device_limits COMMAND test_device_limits)
set_tests_properties(test_device_limits PROPERTIES WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/..)

add_executable(test_output_runtime test_output_runtime.cpp)
target_link_libraries(test_output_runtime PRIVATE noisemaker-qt Qt6::Core)
add_test(NAME test_output_runtime COMMAND test_output_runtime)

add_executable(test_automation test_automation.cpp)
target_link_libraries(test_automation PRIVATE noisemaker-qt Qt6::Core)
add_test(NAME test_automation COMMAND test_automation)
set_tests_properties(test_automation PROPERTIES WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/..)

add_executable(test_frame_export test_frame_export.cpp)
target_link_libraries(test_frame_export PRIVATE noisemaker-qt Qt6::Core Qt6::Gui Qt6::OpenGL)
add_test(NAME test_frame_export COMMAND test_frame_export)
set_tests_properties(test_frame_export PROPERTIES WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/..)

add_executable(test_host_inputs test_host_inputs.cpp)
target_link_libraries(test_host_inputs PRIVATE noisemaker-qt Qt6::Core Qt6::Gui Qt6::OpenGL)
add_test(NAME test_host_inputs COMMAND test_host_inputs)
set_tests_properties(test_host_inputs PROPERTIES WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/..)

add_executable(test_midi_state test_midi_state.cpp)
target_link_libraries(test_midi_state PRIVATE noisemaker-qt Qt6::Core Qt6::Gui Qt6::OpenGL)
add_test(NAME test_midi_state COMMAND test_midi_state)
set_tests_properties(test_midi_state PROPERTIES WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/..)

add_executable(test_audio_input test_audio_input.cpp)
target_link_libraries(test_audio_input PRIVATE noisemaker-qt Qt6::Core Qt6::Gui Qt6::OpenGL)
add_test(NAME test_audio_input COMMAND test_audio_input)
set_tests_properties(test_audio_input PROPERTIES WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/..)

add_executable(test_text_texture test_text_texture.cpp)
target_link_libraries(test_text_texture PRIVATE noisemaker-qt Qt6::Core Qt6::Gui Qt6::OpenGL)
add_test(NAME test_text_texture COMMAND test_text_texture)
set_tests_properties(test_text_texture PROPERTIES WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/..)

add_executable(test_backend_lifecycle test_backend_lifecycle.cpp)
target_link_libraries(test_backend_lifecycle PRIVATE noisemaker-qt Qt6::Core Qt6::Gui Qt6::OpenGL)
add_test(NAME test_backend_lifecycle COMMAND test_backend_lifecycle)
set_tests_properties(test_backend_lifecycle PROPERTIES WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/..)

if(NM_QT_BUILD_QUICK)
    add_executable(test_quick_item test_quick_item.cpp)
    target_link_libraries(test_quick_item PRIVATE noisemaker-qt-quick Qt6::Quick Qt6::OpenGL)
    add_test(NAME test_quick_item COMMAND test_quick_item)
    set_tests_properties(test_quick_item PROPERTIES WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/..)
endif()

if(NM_QT_BUILD_TOOLS)
    add_executable(test_nm_render_cli test_nm_render_cli.cpp)
    target_link_libraries(test_nm_render_cli PRIVATE Qt6::Core)
    add_test(NAME test_nm_render_cli COMMAND test_nm_render_cli $<TARGET_FILE:nm-render> ${PROJECT_SOURCE_DIR}/noisemaker)

    # Focused render checks for synced effect behavior on non-square frames
    # (the corpus sweep renders every fixture at a square 256 x 256).
    add_executable(test_ported_effect_geometry test_ported_effect_geometry.cpp)
    target_link_libraries(test_ported_effect_geometry PRIVATE Qt6::Core Qt6::Gui)
    add_test(NAME test_ported_effect_geometry COMMAND test_ported_effect_geometry $<TARGET_FILE:nm-render> ${PROJECT_SOURCE_DIR}/noisemaker)
endif()

# The export kit's host input code (export-kit/kit/src), built against
# this tree the way the kit builds it against its vendored engine.
add_executable(test_export_kit_host test_export_kit_host.cpp
    ${PROJECT_SOURCE_DIR}/../export-kit/kit/src/host_inputs.h
    ${PROJECT_SOURCE_DIR}/../export-kit/kit/src/host_inputs.cpp)
target_include_directories(test_export_kit_host PRIVATE ${PROJECT_SOURCE_DIR}/../export-kit/kit/src)
target_link_libraries(test_export_kit_host PRIVATE noisemaker-qt Qt6::Core Qt6::Gui Qt6::OpenGL)
add_test(NAME test_export_kit_host COMMAND test_export_kit_host)
set_tests_properties(test_export_kit_host PROPERTIES WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/..)

# Compiler track (T8-T10) tests, same plain-executable convention.
add_executable(test_lexer test_lexer.cpp)
target_link_libraries(test_lexer PRIVATE noisemaker-qt Qt6::Core)
add_test(NAME test_lexer COMMAND test_lexer)

add_executable(test_parser test_parser.cpp)
target_link_libraries(test_parser PRIVATE noisemaker-qt Qt6::Core)
add_test(NAME test_parser COMMAND test_parser)

# T9 (registry + validator), same plain-executable convention. Unlike
# test_lexer/test_parser (pure in-memory string -> AST, no file I/O), these
# two load the real qt/noisemaker/effects/**.json catalog via
# EffectRegistry::defaultDataRoot() (CWD-relative "qt/noisemaker" --
# effect_registry.h). ctest's default working directory is the test's own
# build-tree directory (qt/build-compiler/tests), NOT the repo root, so
# without WORKING_DIRECTORY here defaultDataRoot() silently resolves to a
# nonexistent path and both tests fail every check (verified: caught by a
# from-scratch `ctest --test-dir qt/build-compiler` run, which failed both
# even though running the binaries directly from the repo root passed
# every check -- see task report). Pin it to the repo root explicitly
# rather than teach EffectRegistry an executable-relative fallback (main.
# cpp's resolveDataRoot() equivalent) that would depend on the exact
# build-tree depth of whichever binary calls it.
add_executable(test_registry test_registry.cpp)
target_link_libraries(test_registry PRIVATE noisemaker-qt Qt6::Core)
add_test(NAME test_registry COMMAND test_registry)
set_tests_properties(test_registry PROPERTIES WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/..)

add_executable(test_validator test_validator.cpp)
target_link_libraries(test_validator PRIVATE noisemaker-qt Qt6::Core)
add_test(NAME test_validator COMMAND test_validator)
set_tests_properties(test_validator PROPERTIES WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/..)

add_executable(test_effect_validator test_effect_validator.cpp)
target_link_libraries(test_effect_validator PRIVATE noisemaker-qt Qt6::Core)
add_test(NAME test_effect_validator COMMAND test_effect_validator)
set_tests_properties(test_effect_validator PROPERTIES WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/..)

add_executable(test_uniform_aliases test_uniform_aliases.cpp)
target_link_libraries(test_uniform_aliases PRIVATE noisemaker-qt Qt6::Core Qt6::Gui)
add_test(NAME test_uniform_aliases COMMAND test_uniform_aliases)
set_tests_properties(test_uniform_aliases PROPERTIES WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/..)

add_executable(test_js_syntax test_js_syntax.cpp)
target_link_libraries(test_js_syntax PRIVATE noisemaker-qt Qt6::Core)
add_test(NAME test_js_syntax COMMAND test_js_syntax)

add_executable(test_js_number test_js_number.cpp)
target_link_libraries(test_js_number PRIVATE noisemaker-qt Qt6::Core)
add_test(NAME test_js_number COMMAND test_js_number)

# Parity-gate helper (NOT a ctest case -- like dump_lex.cpp/dump_parse.cpp,
# this is CLI plumbing consumed by parity/check_registry.mjs, not a
# pass/fail assertion binary). Prints EffectRegistry::dumpSummary() as
# JSON for the given dataRoot (argv[1], default EffectRegistry::
# defaultDataRoot()). Lives here rather than in qt/tools/nm-render/ because
# check_registry.mjs must go green in Step 1, before the validator (and
# its dump_validate.cpp candidate binary) exist -- see task report.
add_executable(registry_dump registry_dump.cpp)
target_link_libraries(registry_dump PRIVATE noisemaker-qt Qt6::Core)

# Parity-gate helper (NOT a ctest case) -- candidate side of
# parity/check_func_bodies_differential.mjs (the retained V8
# differential corpus; see the mjs header for the line protocol).
add_executable(js_syntax_dump js_syntax_dump.cpp)
target_link_libraries(js_syntax_dump PRIVATE noisemaker-qt Qt6::Core)

# T10 (expander): same plain-executable convention.
add_executable(test_expander test_expander.cpp)
target_link_libraries(test_expander PRIVATE noisemaker-qt Qt6::Core)
add_test(NAME test_expander COMMAND test_expander)
set_tests_properties(test_expander PROPERTIES WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/..)

add_executable(test_resources test_resources.cpp)
target_link_libraries(test_resources PRIVATE noisemaker-qt Qt6::Core)
add_test(NAME test_resources COMMAND test_resources)

# Parity-gate helper (NOT a ctest case) -- candidate side of
# parity/check_expand.mjs. See expand_dump.cpp header for why this is a
# standalone binary rather than an nm-render flag (no --dump-expand slot
# was pre-declared in flag_hooks.h at T3; mirrors registry_dump.cpp's own
# precedent exactly).
add_executable(expand_dump expand_dump.cpp)
target_link_libraries(expand_dump PRIVATE noisemaker-qt Qt6::Core)

# Parity-gate helper (NOT a ctest case) -- candidate side of
# parity/check_midi_state.mjs (reference MidiState replay).
add_executable(midi_state_dump midi_state_dump.cpp)
target_link_libraries(midi_state_dump PRIVATE noisemaker-qt Qt6::Core)

# Parity-gate helper (NOT a ctest case) -- candidate side of
# parity/check_audio_analyzer.mjs (Chromium AnalyserNode oracle).
add_executable(audio_analyzer_dump audio_analyzer_dump.cpp)
target_link_libraries(audio_analyzer_dump PRIVATE noisemaker-qt Qt6::Core)

# Parity-gate helper (NOT a ctest case) -- candidate side of
# parity/check_audio_state.mjs (reference AudioState replay).
add_executable(audio_state_dump audio_state_dump.cpp)
target_link_libraries(audio_state_dump PRIVATE noisemaker-qt Qt6::Core)

# Parity-gate helper (NOT a ctest case) -- candidate side of
# parity/check_text_canvas.mjs (Chromium 2D canvas text oracle).
add_executable(text_texture_dump text_texture_dump.cpp)
target_link_libraries(text_texture_dump PRIVATE noisemaker-qt Qt6::Core Qt6::Gui)

add_executable(test_obj_parser test_obj_parser.cpp)
target_link_libraries(test_obj_parser PRIVATE noisemaker-qt Qt6::Core)
add_test(NAME test_obj_parser COMMAND test_obj_parser)
set_tests_properties(test_obj_parser PROPERTIES WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/..)

add_executable(test_mesh_render test_mesh_render.cpp)
target_link_libraries(test_mesh_render PRIVATE noisemaker-qt Qt6::Core Qt6::Gui Qt6::OpenGL)
add_test(NAME test_mesh_render COMMAND test_mesh_render)
set_tests_properties(test_mesh_render PROPERTIES WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/..)

# Parity-gate helper (NOT a ctest case) -- candidate side of
# parity/check_obj_parser.mjs (reference obj-parser.js oracle).
add_executable(obj_parser_dump obj_parser_dump.cpp)
target_link_libraries(obj_parser_dump PRIVATE noisemaker-qt Qt6::Core)

# Parity-gate helper (NOT a ctest case) -- candidate side of
# parity/check_async_overlay.mjs (Chromium asyncInit overlay oracle).
add_executable(async_overlay_dump async_overlay_dump.cpp)
target_link_libraries(async_overlay_dump PRIVATE noisemaker-qt Qt6::Core)

add_executable(test_async_overlay test_async_overlay.cpp)
target_link_libraries(test_async_overlay PRIVATE noisemaker-qt Qt6::Core Qt6::Gui Qt6::OpenGL)
add_test(NAME test_async_overlay COMMAND test_async_overlay)
set_tests_properties(test_async_overlay PROPERTIES WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/..)

add_executable(test_contracts_2x test_contracts_2x.cpp)
target_link_libraries(test_contracts_2x PRIVATE noisemaker-qt Qt6::Core Qt6::Gui Qt6::OpenGL)
add_test(NAME test_contracts_2x COMMAND test_contracts_2x)
set_tests_properties(test_contracts_2x PROPERTIES WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/..)
