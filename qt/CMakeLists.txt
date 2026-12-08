# Noisemaker for Qt: static library, optional Qt Quick item, nm-render CLI,
# and unit tests.
#
# Embedding: a host may add this directory with add_subdirectory() or
# FetchContent. Tools, tests, the Qt Quick item and install rules then
# default OFF, so the host's build and ctest contain only the library. Set
# the options below to override. The host locates the runtime data tree
# through NOISEMAKER_QT_DATA_ROOT (also exported as NOISEMAKER_QT_DATA_DIR
# and as the NOISEMAKER_QT_DATA_ROOT property of the noisemaker-qt target).
# Link the library as noisemaker-qt::noisemaker-qt and the item as
# noisemaker-qt::quick, the names the installed package exports.
cmake_minimum_required(VERSION 3.21)
# The version is the port's release series; export-kit/kit.config.json
# "series" states the same series for the export kit releases
# (kit-qt-v<series>.<n>), checked below.
project(noisemaker-qt VERSION 2.0 LANGUAGES CXX)

option(NM_QT_BUILD_TOOLS "Build the nm-render CLI" ${PROJECT_IS_TOP_LEVEL})
option(NM_QT_BUILD_TESTS "Build the unit tests and register them with ctest" ${PROJECT_IS_TOP_LEVEL})
option(NM_QT_INSTALL "Generate install rules and the package config" ${PROJECT_IS_TOP_LEVEL})

set(_nm_kit_config "${CMAKE_CURRENT_SOURCE_DIR}/../export-kit/kit.config.json")
if(EXISTS "${_nm_kit_config}")
    file(READ "${_nm_kit_config}" _nm_kit_json)
    string(JSON _nm_kit_series GET "${_nm_kit_json}" series)
    if(NOT _nm_kit_series STREQUAL PROJECT_VERSION)
        message(FATAL_ERROR "project VERSION ${PROJECT_VERSION} differs from export-kit/kit.config.json series ${_nm_kit_series}")
    endif()
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 COMPONENTS Core Gui OpenGL REQUIRED)
if(Qt6_VERSION VERSION_LESS 6.9)
    message(WARNING "Qt ${Qt6_VERSION} cannot set a variable font's weight axis (added in Qt 6.9): "
                    "filter/text draws the bundled Nunito at its default ExtraLight weight. "
                    "Qt 6.9 or later is supported.")
endif()
find_package(Qt6 QUIET OPTIONAL_COMPONENTS Quick)
set(_nm_quick_default OFF)
if(PROJECT_IS_TOP_LEVEL AND Qt6Quick_FOUND)
    set(_nm_quick_default ON)
endif()
option(NM_QT_BUILD_QUICK "Build the Qt Quick item library noisemaker-qt-quick (needs Qt6 Quick)" ${_nm_quick_default})

include(${CMAKE_CURRENT_SOURCE_DIR}/noisemaker/runtime/sources.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/noisemaker/compiler/sources.cmake)

add_library(noisemaker-qt STATIC
    ${NM_RUNTIME_SOURCES}
    ${NM_COMPILER_SOURCES}
)
target_include_directories(noisemaker-qt PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/noisemaker
)
target_link_libraries(noisemaker-qt PUBLIC Qt6::Core Qt6::Gui Qt6::OpenGL)
# filter/text resolves the font families macOS hides from Qt's font
# database through CoreText (runtime/text_texture.cpp). The installed
# package config links the same frameworks.
set(NM_QT_PLATFORM_LINK_LIBRARIES "")
if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    set(NM_QT_PLATFORM_LINK_LIBRARIES "-framework CoreText" "-framework CoreFoundation")
    target_link_libraries(noisemaker-qt PRIVATE ${NM_QT_PLATFORM_LINK_LIBRARIES})
endif()
target_compile_features(noisemaker-qt PUBLIC cxx_std_17)
add_library(noisemaker-qt::noisemaker-qt ALIAS noisemaker-qt)
# CPU-side arithmetic mirrors the JavaScript reference, which never fuses a
# multiply and add. Clang contracts `a + b * c` into one FMA by default on
# arm64 (measured: midi() CC 64 -> rotation 1.4173228346456668 instead of
# the reference 1.4173228346456597), and GCC does so with FMA-capable
# targets. Explicit std::fma (audio_analyzer.cpp, arm64 Chromium down-mix)
# is unaffected.
target_compile_options(noisemaker-qt PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-ffp-contract=off>)

# Optional Qt Quick item, nm::NoisemakerItem (quick/noisemaker_item.h).
# Linked as noisemaker-qt::quick, the name the installed package exports
# for find_package(noisemaker-qt COMPONENTS Quick).
if(NM_QT_BUILD_QUICK)
    find_package(Qt6 COMPONENTS Quick REQUIRED)
    add_library(noisemaker-qt-quick STATIC quick/noisemaker_item.h quick/noisemaker_item.cpp)
    target_link_libraries(noisemaker-qt-quick PUBLIC noisemaker-qt Qt6::Quick)
    add_library(noisemaker-qt::quick ALIAS noisemaker-qt-quick)
endif()

# Runtime data tree (shaders/, effects/ and share/meshes/) for
# nm::Backend::setup() and nm::EffectRegistry::loadAll(). Visible to a
# parent project through the cache and through a target property.
set(NOISEMAKER_QT_DATA_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/noisemaker"
    CACHE INTERNAL "noisemaker-qt runtime data root (shaders/, effects/, share/)")
set(NOISEMAKER_QT_DATA_DIR "${NOISEMAKER_QT_DATA_ROOT}"
    CACHE INTERNAL "Alias of NOISEMAKER_QT_DATA_ROOT")
set_target_properties(noisemaker-qt PROPERTIES
    NOISEMAKER_QT_DATA_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/noisemaker")

if(NM_QT_BUILD_TOOLS)
    # nm-render CLI sources are GLOB'd (not listed explicitly) so that later
    # tasks can drop in new translation units — dump_*.cpp (compiler track:
    # T8/T9/T10) and any render_*.cpp (renderer track: T5's --samples) — that
    # register into main.cpp's pre-declared flag hooks (flag_hooks.h) without
    # this file ever being edited again. CONFIGURE_DEPENDS re-globs on
    # reconfigure/build with generators that support it (Ninja, Makefiles).
    file(GLOB NM_RENDER_CLI_SOURCES CONFIGURE_DEPENDS
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/nm-render/*.cpp
    )
    add_executable(nm-render ${NM_RENDER_CLI_SOURCES})
    set_target_properties(nm-render PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
    target_link_libraries(nm-render PRIVATE noisemaker-qt Qt6::Core Qt6::Gui Qt6::OpenGL)
endif()

if(NM_QT_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# ---------------------------------------------------------------- install / find_package
# Makes libnoisemaker-qt consumable via find_package(noisemaker-qt CONFIG).
# A hand-rolled IMPORTED-target config defines the target against the
# installed layout (cmake/noisemaker-qt-config.cmake.in).
if(NM_QT_INSTALL)
    include(GNUInstallDirs)

    install(TARGETS noisemaker-qt
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    )
    if(NM_QT_BUILD_TOOLS)
        # nm-render finds the installed data at <bindir>/../share/noisemaker-qt/noisemaker.
        # Keep the Qt library directory in the installed binary's rpath: Qt's
        # own macOS and Linux packages name their libraries @rpath/..., and
        # the install step drops the build-tree rpath.
        set_target_properties(nm-render PROPERTIES INSTALL_RPATH_USE_LINK_PATH TRUE)
        install(TARGETS nm-render RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    endif()
    if(NM_QT_BUILD_QUICK)
        install(TARGETS noisemaker-qt-quick ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
        install(FILES quick/noisemaker_item.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/noisemaker-qt/quick)
    endif()

    # Public headers: mirrors the two PUBLIC include roots set above (qt/ and
    # qt/noisemaker/) so both `#include "noisemaker/runtime/backend.h"` and
    # `#include "runtime/backend.h"` keep working for an installed consumer,
    # exactly as they do in-tree (see noisemaker-qt-config.cmake.in). compiler/
    # and runtime/ installed separately (rather than the whole noisemaker/ tree
    # in one call) so FILES_MATCHING's directory-mirroring doesn't also create
    # hundreds of empty directories for the sibling shaders/effects subtrees,
    # which contain no headers at all.
    install(DIRECTORY noisemaker/compiler/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/noisemaker-qt/noisemaker/compiler
        FILES_MATCHING PATTERN "*.h"
    )
    install(DIRECTORY noisemaker/runtime/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/noisemaker-qt/noisemaker/runtime
        FILES_MATCHING PATTERN "*.h"
    )

    # Runtime shader/effect data: nm::Backend / nm::EffectRegistry load these
    # from a filesystem `dataRoot` at RUNTIME, never compiled in (see
    # docs/GRAPH-JSON-SCHEMA.md "Qt consumer", PORTING-GUIDE.md). Installed
    # alongside the lib so an installed-package consumer can actually render,
    # not merely link.
    install(DIRECTORY noisemaker/shaders DESTINATION ${CMAKE_INSTALL_DATADIR}/noisemaker-qt/noisemaker)
    install(DIRECTORY noisemaker/effects DESTINATION ${CMAKE_INSTALL_DATADIR}/noisemaker-qt/noisemaker)
    install(DIRECTORY noisemaker/legacy_1x DESTINATION ${CMAKE_INSTALL_DATADIR}/noisemaker-qt/noisemaker)
    # UI-only effect metadata (labels, control kinds, categories, steps, help text) for hosts
    # that build parameter controls; generated by tools/convert-effects-ui.mjs, gated by
    # parity/check_effects_ui.mjs. The renderer never reads it.
    install(DIRECTORY noisemaker/effects-ui DESTINATION ${CMAKE_INSTALL_DATADIR}/noisemaker-qt/noisemaker)
    # filter/text's default family (nm::registerBundledFonts), with its OFL.
    install(DIRECTORY noisemaker/fonts DESTINATION ${CMAKE_INSTALL_DATADIR}/noisemaker-qt/noisemaker)
    # Built-in OBJ meshes (effect definition builtinMeshes paths, relative to
    # the data root) that hosts load for render/meshLoader.
    install(DIRECTORY noisemaker/share DESTINATION ${CMAKE_INSTALL_DATADIR}/noisemaker-qt/noisemaker)

    set(NM_QT_CONFIG_LINK_LIBRARIES Qt6::Core Qt6::Gui Qt6::OpenGL ${NM_QT_PLATFORM_LINK_LIBRARIES})
    configure_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/noisemaker-qt-config.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/noisemaker-qt-config.cmake
        @ONLY
    )
    # 0.x series: a new minor version may break the API.
    include(CMakePackageConfigHelpers)
    write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/noisemaker-qt-config-version.cmake
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMinorVersion
    )
    install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/noisemaker-qt-config.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/noisemaker-qt-config-version.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/noisemaker-qt
    )
    install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/../LICENSE DESTINATION ${CMAKE_INSTALL_DOCDIR})
    install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/noisemaker/compiler/acorn-LICENSE.txt DESTINATION ${CMAKE_INSTALL_DOCDIR})
    install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/noisemaker/runtime/skia-LICENSE.txt DESTINATION ${CMAKE_INSTALL_DOCDIR})
endif()
