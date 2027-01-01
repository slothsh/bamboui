# Copyright 2026 BamboUI Contributors
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.22)
project(BamboUI VERSION 0.0.2 LANGUAGES C CXX)

if(APPLE)
    enable_language(OBJCXX)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "Minimum macOS deployment target")
endif()

# Native Windows builds (MSVC/clang-cl on Windows) resolve dependencies with
# find_package (vcpkg/system) and embed assets as resources. The Linux cross
# build from build.sh keeps the pkg-config + GNU .s/.incbin path unchanged.
if(WIN32 AND NOT CMAKE_CROSSCOMPILING)
    set(BAMBOO_NATIVE_WINDOWS ON)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
    if(MSVC)
        add_compile_options(
            "$<$<COMPILE_LANGUAGE:C>:/utf-8>"
            "$<$<COMPILE_LANGUAGE:CXX>:/utf-8>")
    endif()
    # Every example's POST_BUILD copies assets/ into the same output directory;
    # linking them one at a time avoids concurrent directory copies colliding
    # on Windows (compilation still runs fully parallel).
    if(CMAKE_GENERATOR MATCHES "Ninja")
        set_property(GLOBAL APPEND PROPERTY JOB_POOLS bamboo_link_pool=1)
        set(CMAKE_JOB_POOL_LINK bamboo_link_pool)
    endif()
else()
    set(BAMBOO_NATIVE_WINDOWS OFF)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    # Optimized by default: UI startup is dominated by image/SVG decode and
    # text rasterization, which are dramatically slower in an unoptimized
    # build. Use -DCMAKE_BUILD_TYPE=Debug when debugging.
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release RelWithDebInfo MinSizeRel)
endif()

include(cmake/Dependencies.cmake)
include(cmake/BambooCppString.cmake)
include(cmake/BambooComponents.cmake)
include(cmake/BambooIcons.cmake)
include(cmake/BambooAnims.cmake)
include(cmake/BambooShaders.cmake)
include(cmake/BambooAppMetadata.cmake)

# ── Shaders → header ────────────────────────────────────────────────────────
set(BAMBOO_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${BAMBOO_GENERATED_DIR}")

include(cmake/BambooHot.cmake)
if(BAMBOO_HOT)
    bamboo_hot_abi()
endif()

# Installed SVG packages get C++ import headers under generated/node_modules.
bamboo_generate_icon_imports("${CMAKE_CURRENT_SOURCE_DIR}/node_modules"
                              "${BAMBOO_GENERATED_DIR}")

# Embedding happens at configure time; make shader edits trigger a rerun.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/rect.wgsl"
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/text.wgsl"
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/image.wgsl"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/effects/blur/effects.wgsl"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/effects/blur/box_blur.wgsl"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/effects/blur/pyramid.wgsl"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/effects/liquid_glass/liquid_glass.wgsl"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/effects/backdrop/mip_down.wgsl"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/effects/grain/grain.wgsl"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/effects/border_beam/border_beam.wgsl"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/effects/vibrancy/vibrancy.wgsl"
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/tri.wgsl"
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/filter.wgsl")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/shaders/rect.wgsl" BAMBOO_RECT_WGSL)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/shaders/text.wgsl" BAMBOO_TEXT_WGSL)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/shaders/image.wgsl" BAMBOO_IMAGE_WGSL)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/src/render/effects/blur/effects.wgsl" BAMBOO_EFFECTS_WGSL)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/src/render/effects/blur/box_blur.wgsl" BAMBOO_BOX_BLUR_WGSL)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/src/render/effects/blur/pyramid.wgsl" BAMBOO_PYRAMID_WGSL)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/src/render/effects/liquid_glass/liquid_glass.wgsl" BAMBOO_LIQUID_GLASS_WGSL)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/src/render/effects/backdrop/mip_down.wgsl" BAMBOO_MIP_DOWN_WGSL)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/src/render/effects/grain/grain.wgsl" BAMBOO_GRAIN_WGSL)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/src/render/effects/border_beam/border_beam.wgsl" BAMBOO_BORDER_BEAM_WGSL)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/src/render/effects/vibrancy/vibrancy.wgsl" BAMBOO_VIBRANCY_WGSL)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/shaders/tri.wgsl" BAMBOO_TRI_WGSL)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/shaders/filter.wgsl" BAMBOO_FILTER_WGSL)
bamboo_embed_cpp_string(BAMBOO_RECT_WGSL_LIT "${BAMBOO_RECT_WGSL}" "BAMBOO")
bamboo_embed_cpp_string(BAMBOO_TEXT_WGSL_LIT "${BAMBOO_TEXT_WGSL}" "BAMBOO")
bamboo_embed_cpp_string(BAMBOO_IMAGE_WGSL_LIT "${BAMBOO_IMAGE_WGSL}" "BAMBOO")
bamboo_embed_cpp_string(BAMBOO_EFFECTS_WGSL_LIT "${BAMBOO_EFFECTS_WGSL}" "BAMBOO")
bamboo_embed_cpp_string(BAMBOO_BOX_BLUR_WGSL_LIT "${BAMBOO_BOX_BLUR_WGSL}" "BAMBOO")
bamboo_embed_cpp_string(BAMBOO_PYRAMID_WGSL_LIT "${BAMBOO_PYRAMID_WGSL}" "BAMBOO")
bamboo_embed_cpp_string(BAMBOO_LIQUID_GLASS_WGSL_LIT "${BAMBOO_LIQUID_GLASS_WGSL}" "BAMBOO")
bamboo_embed_cpp_string(BAMBOO_MIP_DOWN_WGSL_LIT "${BAMBOO_MIP_DOWN_WGSL}" "BAMBOO")
bamboo_embed_cpp_string(BAMBOO_GRAIN_WGSL_LIT "${BAMBOO_GRAIN_WGSL}" "BAMBOO")
bamboo_embed_cpp_string(BAMBOO_BORDER_BEAM_WGSL_LIT "${BAMBOO_BORDER_BEAM_WGSL}" "BAMBOO")
bamboo_embed_cpp_string(BAMBOO_VIBRANCY_WGSL_LIT "${BAMBOO_VIBRANCY_WGSL}" "BAMBOO")
bamboo_embed_cpp_string(BAMBOO_TRI_WGSL_LIT "${BAMBOO_TRI_WGSL}" "BAMBOO")
bamboo_embed_cpp_string(BAMBOO_FILTER_WGSL_LIT "${BAMBOO_FILTER_WGSL}" "BAMBOO")
file(WRITE "${BAMBOO_GENERATED_DIR}/bamboo_shaders.hpp"
"// Generated by CMake. Do not edit.
#pragma once
namespace bamboo::render {
inline constexpr const char* kRectWGSL = ${BAMBOO_RECT_WGSL_LIT};
inline constexpr const char* kTextWGSL = ${BAMBOO_TEXT_WGSL_LIT};
inline constexpr const char* kImageWGSL = ${BAMBOO_IMAGE_WGSL_LIT};
inline constexpr const char* kEffectsWGSL = ${BAMBOO_EFFECTS_WGSL_LIT};
inline constexpr const char* kBoxBlurWGSL = ${BAMBOO_BOX_BLUR_WGSL_LIT};
inline constexpr const char* kPyramidWGSL = ${BAMBOO_PYRAMID_WGSL_LIT};
inline constexpr const char* kLiquidGlassWGSL = ${BAMBOO_LIQUID_GLASS_WGSL_LIT};
inline constexpr const char* kMipDownWGSL = ${BAMBOO_MIP_DOWN_WGSL_LIT};
inline constexpr const char* kGrainWGSL = ${BAMBOO_GRAIN_WGSL_LIT};
inline constexpr const char* kBorderBeamWGSL = ${BAMBOO_BORDER_BEAM_WGSL_LIT};
inline constexpr const char* kVibrancyWGSL = ${BAMBOO_VIBRANCY_WGSL_LIT};
inline constexpr const char* kTriWGSL = ${BAMBOO_TRI_WGSL_LIT};
inline constexpr const char* kFilterWGSL = ${BAMBOO_FILTER_WGSL_LIT};
} // namespace bamboo::render
")

# WGSL -> SPIR-V at build time with Dawn's bundled Tint. A vertex and a
# fragment module are emitted per shader: WebGPU lets a pipeline take them
# from separate modules, and Tint can only emit one entry point per file.
# The renderer creates modules from these blobs instead of compiling WGSL on
# every application startup.
if(WIN32)
    if(BAMBOO_NATIVE_WINDOWS)
        set(BAMBOO_TINT "${BAMBOO_DAWN_ROOT}/bin/tint.exe")
        if(NOT EXISTS "${BAMBOO_TINT}")
            set(BAMBOO_TINT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/dawn-win/bin/tint.exe")
        endif()
    else()
        # Cross-compiling Windows from Linux: the Windows tint.exe cannot run
        # on the host, so use a host (Linux) Tint from the Linux Dawn package.
        set(_bamboo_host_tint "${CMAKE_CURRENT_SOURCE_DIR}/third_party/dawn/bin/tint")
        if(EXISTS "${_bamboo_host_tint}")
            set(BAMBOO_TINT "${_bamboo_host_tint}")
        else()
            find_program(BAMBOO_HOST_TINT NAMES tint)
            if(BAMBOO_HOST_TINT)
                set(BAMBOO_TINT "${BAMBOO_HOST_TINT}")
            else()
                set(BAMBOO_TINT "${BAMBOO_DAWN_ROOT}/bin/tint.exe")
            endif()
        endif()
    endif()
elseif(APPLE)
    set(BAMBOO_TINT "${BAMBOO_DAWN_ROOT}/bin/tint")
    if(NOT EXISTS "${BAMBOO_TINT}")
        find_program(BAMBOO_HOST_TINT NAMES tint)
        if(BAMBOO_HOST_TINT)
            set(BAMBOO_TINT "${BAMBOO_HOST_TINT}")
        endif()
    endif()
else()
    set(BAMBOO_TINT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/dawn/bin/tint")
endif()
if(NOT EXISTS "${BAMBOO_TINT}")
    message(FATAL_ERROR "Tint not found: ${BAMBOO_TINT}. Set BAMBOO_DAWN_ROOT or install host tint.")
endif()
find_program(BAMBOO_SPIRV_OPT NAMES spirv-opt)
set(BAMBOO_SPIRV_DIR "${BAMBOO_GENERATED_DIR}/spirv")
set(BAMBOO_SPIRV_HEADER "${BAMBOO_GENERATED_DIR}/bamboo_shaders_spirv.hpp")
file(MAKE_DIRECTORY "${BAMBOO_SPIRV_DIR}")
set(BAMBOO_SPIRV_FILES "")
foreach(shader rect text image tri)
    foreach(stage vs fs)
        if(stage STREQUAL "vs")
            set(entry "vs_main")
        else()
            set(entry "fs_main")
        endif()
        set(raw "${BAMBOO_SPIRV_DIR}/${shader}_${stage}.raw.spv")
        set(spv "${BAMBOO_SPIRV_DIR}/${shader}_${stage}.spv")
        add_custom_command(
            OUTPUT "${raw}"
            COMMAND "${BAMBOO_TINT}" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${shader}.wgsl"
                    --format spirv --entry-point "${entry}" -o "${raw}"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${shader}.wgsl" "${BAMBOO_TINT}"
            COMMENT "Tint: ${shader}.wgsl (${entry}) -> SPIR-V"
            VERBATIM)
        if(BAMBOO_SPIRV_OPT)
            add_custom_command(
                OUTPUT "${spv}"
                COMMAND "${BAMBOO_SPIRV_OPT}" -O "${raw}" -o "${spv}"
                DEPENDS "${raw}" "${BAMBOO_SPIRV_OPT}"
                COMMENT "spirv-opt: ${shader}_${stage}"
                VERBATIM)
        else()
            add_custom_command(
                OUTPUT "${spv}"
                COMMAND "${CMAKE_COMMAND}" -E copy "${raw}" "${spv}"
                DEPENDS "${raw}"
                VERBATIM)
        endif()
        list(APPEND BAMBOO_SPIRV_FILES "${spv}")
    endforeach()
endforeach()
add_custom_command(
    OUTPUT "${BAMBOO_SPIRV_HEADER}"
    COMMAND "${CMAKE_COMMAND}" -DSPIRV_DIR:PATH=${BAMBOO_SPIRV_DIR}
            -DOUT_HEADER:FILEPATH=${BAMBOO_SPIRV_HEADER}
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/GenerateSpirvHeader.cmake"
    DEPENDS ${BAMBOO_SPIRV_FILES} "${CMAKE_CURRENT_SOURCE_DIR}/cmake/GenerateSpirvHeader.cmake"
    COMMENT "Embedding SPIR-V shaders"
    VERBATIM)
add_custom_target(bamboo_spirv_header DEPENDS "${BAMBOO_SPIRV_HEADER}")

# Bake the glyph atlas at build time so the first frame never rasterizes
# hundreds of glyphs with FreeType. The runtime loads the binary and the
# generated metadata header. OFF by default: the baked atlas is ~16MB of
# .rodata memcpy-ed into the CPU mirror at every startup; with it off,
# glyphs rasterize on demand (the path every non-baked glyph takes) and
# the mirror itself is lazily paged (see glyph_atlas.hpp). Opt back in
# for platforms where first-frame rasterization jank matters more.
option(BAMBOO_BAKE_GLYPHS "Embed a pre-baked glyph atlas in libbamboo.so" OFF)
set(BAMBOO_BAKED_GLYPHS "${BAMBOO_GENERATED_DIR}/glyph_atlas.bin")
set(BAMBOO_BAKED_GLYPHS_HDR "${BAMBOO_GENERATED_DIR}/bamboo_baked_glyphs.hpp")
if(BAMBOO_BAKE_GLYPHS)
    add_executable(bamboo_bake_glyph_atlas tools/bake_glyph_atlas.cpp)
    target_link_libraries(bamboo_bake_glyph_atlas PRIVATE PkgConfig::FREETYPE2)
    add_custom_command(
        OUTPUT "${BAMBOO_BAKED_GLYPHS}" "${BAMBOO_BAKED_GLYPHS_HDR}"
        COMMAND "$<TARGET_FILE:bamboo_bake_glyph_atlas>"
                "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/Inter-Regular.ttf"
                "${BAMBOO_BAKED_GLYPHS}" "${BAMBOO_BAKED_GLYPHS_HDR}"
        DEPENDS bamboo_bake_glyph_atlas "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/Inter-Regular.ttf"
        COMMENT "Baking glyph atlas"
        VERBATIM)
    add_custom_target(bamboo_baked_glyphs DEPENDS "${BAMBOO_BAKED_GLYPHS}" "${BAMBOO_BAKED_GLYPHS_HDR}")
else()
    if(BAMBOO_NATIVE_WINDOWS)
        set(_bamboo_empty_glyphs "inline constexpr BakedGlyph kBakedGlyphs[1] = {};")
    else()
        set(_bamboo_empty_glyphs "inline constexpr BakedGlyph kBakedGlyphs[] = {};")
    endif()
    file(WRITE "${BAMBOO_BAKED_GLYPHS_HDR}" [=[
#pragma once
#include <cstdint>
namespace bamboo::render {
inline constexpr int kBakedAtlasSize = 2048;
inline constexpr const char* kBakedAtlasPath = "";
struct BakedGlyph { uint32_t glyph, size_q; uint16_t weight; uint8_t italic; float u0,v0,u1,v1,w,h,bx,by; };
]=] "${_bamboo_empty_glyphs}\n" [=[
inline constexpr int kBakedPackX = 1, kBakedPackY = 1, kBakedPackRowH = 0;
} // namespace bamboo::render
]=])
    add_custom_target(bamboo_baked_glyphs)
endif()

# Embed the baked atlas and the default font into libbamboo.so, so copying the
# .so to any directory is enough: there are no data files to find at runtime.
# A generated .s with .incbin turns each file into a .rodata symbol; FreeType
# reads the font from memory and the atlas is copied straight into the texture.
set(BAMBOO_EMBEDDED_SOURCES "")
if(BAMBOO_NATIVE_WINDOWS)
    # MSVC does not assemble GNU .s/.incbin. Embed the same blobs as RT_RCDATA
    # resources and read them through src/core/embedded_blob_win.cpp. Resource
    # IDs must match src/core/embedded_blob.hpp.
    enable_language(RC)
    set(_bamboo_rc "${BAMBOO_GENERATED_DIR}/bamboo_embedded_assets.rc")
    set(_bamboo_rc_text "#include <winres.h>\n")
    set(_bamboo_rc_deps "")
    if(BAMBOO_BAKE_GLYPHS)
        string(REPLACE "\\" "/" _bamboo_atlas_rc "${BAMBOO_BAKED_GLYPHS}")
        string(APPEND _bamboo_rc_text "1001 RCDATA \"${_bamboo_atlas_rc}\"\n")
        list(APPEND _bamboo_rc_deps "${BAMBOO_BAKED_GLYPHS}")
    endif()
    set(_bamboo_win_blobs
        "1002|${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/Inter-Regular.ttf"
        "1003|${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/ObelMono-Regular.ttf"
        "1004|${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/Lilex-Regular.ttf"
        "1005|${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/Lilex-Bold.ttf"
        "1006|${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/Lilex-Italic.ttf"
        "1007|${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/Lilex-BoldItalic.ttf")
    foreach(_blob IN LISTS _bamboo_win_blobs)
        string(REPLACE "|" ";" _parts "${_blob}")
        list(GET _parts 0 _id)
        list(GET _parts 1 _input)
        # rc.exe treats backslash sequences as escapes inside quoted paths;
        # forward slashes avoid "\a" (assets) silently turning into a bell.
        string(REPLACE "\\" "/" _input_rc "${_input}")
        string(APPEND _bamboo_rc_text "${_id} RCDATA \"${_input_rc}\"\n")
        list(APPEND _bamboo_rc_deps "${_input}")
    endforeach()
    file(WRITE "${_bamboo_rc}" "${_bamboo_rc_text}")
    set_source_files_properties("${_bamboo_rc}" PROPERTIES
        GENERATED TRUE
        OBJECT_DEPENDS "${_bamboo_rc_deps}")
    list(APPEND BAMBOO_EMBEDDED_SOURCES "${_bamboo_rc}")
else()
enable_language(ASM)
foreach(_blob IN ITEMS atlas font mono lilex lilex_bold lilex_italic lilex_bold_italic)
    set(_asm "${BAMBOO_GENERATED_DIR}/bamboo_${_blob}_blob.s")
    if(_blob STREQUAL "atlas" AND NOT BAMBOO_BAKE_GLYPHS)
        # Empty blob: symbols resolve with size 0, so GlyphAtlas::init skips
        # the baked load and rasterizes on demand instead.
        file(WRITE "${_asm}"
"    .section .rodata
    .balign 64
    .global bamboo_atlas_start
    .global bamboo_atlas_end
bamboo_atlas_start:
bamboo_atlas_end:
")
        list(APPEND BAMBOO_EMBEDDED_SOURCES "${_asm}")
        continue()
    endif()
    if(_blob STREQUAL "atlas")
        set(_input "${BAMBOO_BAKED_GLYPHS}")
    elseif(_blob STREQUAL "mono")
        # Editor default mono: Obel Mono (Innerta / scrakk-web editor font).
        set(_input "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/ObelMono-Regular.ttf")
    elseif(_blob STREQUAL "lilex")
        set(_input "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/Lilex-Regular.ttf")
    elseif(_blob STREQUAL "lilex_bold")
        set(_input "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/Lilex-Bold.ttf")
    elseif(_blob STREQUAL "lilex_italic")
        set(_input "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/Lilex-Italic.ttf")
    elseif(_blob STREQUAL "lilex_bold_italic")
        set(_input "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/Lilex-BoldItalic.ttf")
    else()
        set(_input "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/Inter-Regular.ttf")
    endif()
    set(_asm "${BAMBOO_GENERATED_DIR}/bamboo_${_blob}_blob.s")
    file(WRITE "${_asm}"
"    .section .rodata
    .balign 64
    .global bamboo_${_blob}_start
    .global bamboo_${_blob}_end
bamboo_${_blob}_start:
    .incbin \"${_input}\"
bamboo_${_blob}_end:
")
    list(APPEND BAMBOO_EMBEDDED_SOURCES "${_asm}")
endforeach()
set_source_files_properties(${BAMBOO_EMBEDDED_SOURCES} PROPERTIES GENERATED TRUE)
# Re-assemble when the freshly baked atlas changes, not only when the .s does.
if(BAMBOO_BAKE_GLYPHS AND NOT BAMBOO_NATIVE_WINDOWS)
    set_source_files_properties("${BAMBOO_GENERATED_DIR}/bamboo_atlas_blob.s"
        PROPERTIES OBJECT_DEPENDS "${BAMBOO_BAKED_GLYPHS}")
endif()
endif()
add_custom_target(bamboo_embedded_assets)
add_dependencies(bamboo_embedded_assets bamboo_baked_glyphs)

# ── Core sources ────────────────────────────────────────────────────────────
set(BAMBOO_CORE_SOURCES
    src/core/app.cpp
    src/core/bench.cpp
    src/core/bindings.cpp
    src/core/retained.cpp
    src/core/embedded.cpp
    src/core/embedded_c.cpp
    src/core/frame.cpp
    src/core/inspector.cpp
    src/core/log.cpp
    src/core/open_url.cpp
    src/core/shortcuts.cpp
    src/core/scroll.cpp
    src/core/state.cpp
    src/core/dragdrop.cpp
    src/hot/build.cpp
    src/hot/dispatch.cpp
    src/hot/hot.cpp
    src/hot/module.cpp
    src/hot/repl.cpp
    src/hot/supervisor.cpp
    src/hot/watch.cpp
    src/gpu/dawn/context.cpp
    src/gpu/dawn/adapter_select.cpp
    src/gpu/dawn/vulkan_icd.cpp
    src/gpu/dawn/offscreen.cpp
    src/gpu/limits.cpp
    src/gpu/device.cpp
    src/gpu/shared_texture.cpp
    src/gpu/resources.cpp
    src/gpu/shader.cpp
    src/gpu/bindgroups.cpp
    src/gpu/pipeline_cache.cpp
    src/gpu/command.cpp
    src/gpu/bridge.cpp
    src/gpu/instanced_shapes.cpp
    src/render/renderer.cpp
    src/render/software_render.cpp
    src/render/mirror_buffer.cpp
    src/render/effects/effect_backend.cpp
    src/render/effects/blur/blur_effect.cpp
    src/render/effects/liquid_glass/liquid_glass_effect.cpp
    src/render/effects/backdrop/backdrop.cpp
    src/render/effects/filter/filter_effect.cpp
    src/render/effects/grain/grain_effect.cpp
    src/render/effects/border_beam/border_beam_effect.cpp
    src/render/glyph_atlas.cpp
    src/render/icon_atlas.cpp
    src/render/image_cache.cpp
    src/render/shader_surface_library.cpp
    src/render/shader_surface_runtime.cpp
    src/render/shader_surface_gpu.cpp
    src/render/gpu_surfaces.cpp
    src/render/canvas_batches.cpp
    src/render/effects/custom_effect.cpp
    src/effects/post_effect_library.cpp
    src/effects/post_effect_chain.cpp
    src/canvas/canvas2d.cpp
    src/canvas/canvas_preset.cpp
    src/scene3d/math.cpp
    src/scene3d/mesh.cpp
    src/scene3d/scene.cpp
    src/scene3d/scene_library.cpp
    src/scene3d/renderer.cpp
    src/native/module.cpp
    src/native/native_surface.cpp
    src/native/primitives.cpp
    src/native/gpu_c.cpp
    src/layout/layout.cpp
    src/text/font_db.cpp
    src/text/font_fetcher.cpp
    src/text/icu_dynamic.cpp
    src/text/text_layout.cpp
    src/icons/icon_pack.cpp
    src/anim/anim.cpp
    src/anim/clip.cpp
    src/anim/css_animation.cpp
    src/anim/css_effect.cpp
    src/anim/css_events.cpp
    src/anim/css_layout.cpp
    src/anim/css_timeline.cpp
    src/anim/css_transition_runtime.cpp
    src/anim/flip.cpp
    src/anim/css_parser.cpp
    src/anim/css_properties.cpp
    src/anim/css_transitions.cpp
    src/anim/library.cpp
    src/anim/lift.cpp
    src/anim/timing.cpp
    src/anim/wiring.cpp
    src/input/input.cpp
    src/input/bounds_index.cpp
    src/ime/config.cpp
    src/ime/text.cpp
    src/ime/keymap.cpp
    src/ime/service.cpp
    src/ime/backend_registry.cpp
    src/ime/fake_backend.cpp
    src/ime/ibus_backend.cpp
    src/ime/xim_backend.cpp
    src/ime/windows_backend.cpp
    src/ui/clip_path.cpp
    src/ui/color.cpp
    src/ui/filter.cpp
    src/ui/style.cpp
    src/ui/transform.cpp
    src/ui/theme.cpp
    src/component/manifest.cpp
    src/component/registry.cpp
    src/component/watch.cpp
    src/devtools/devtools.cpp
    src/devtools/server.cpp src/devtools/inspector.cpp
    src/platform/desktop/backend.cpp
)
if(BAMBOO_NATIVE_WINDOWS)
    list(APPEND BAMBOO_CORE_SOURCES src/core/embedded_blob_win.cpp
                                    src/core/dawn_stl_shim_win.cpp)
endif()
if(CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC" AND NOT BAMBOO_NATIVE_WINDOWS)
    # Link-time stubs for the MSVC-ABI cross build only. Elsewhere they would be
    # exported and replace the real C++ runtime (__dynamic_cast and others) for
    # the whole process.
    list(APPEND BAMBOO_CORE_SOURCES src/core/sse_intrinsics_shim.c)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND BAMBOO_CORE_SOURCES
        src/platform/desktop/x11.cpp
        src/platform/desktop/wayland.cpp
        src/platform/linux/file_portal.cpp
        src/platform/linux/gio_dynamic.cpp
        src/platform/linux/x11_cpu_present.cpp)
elseif(WIN32)
    list(APPEND BAMBOO_CORE_SOURCES
        src/platform/desktop/win32.cpp
        src/platform/desktop/win32_cpu_present.cpp)
elseif(APPLE)
    list(APPEND BAMBOO_CORE_SOURCES
        src/platform/desktop/macos.mm
        src/gpu/dawn/macos_surface.mm)
endif()

# ── Components (discovered from components/<id>/data/component.json) ────────
bamboo_scan_components(BAMBOO_COMPONENT_SOURCES BAMBOO_COMPONENT_TABLE)
if(APPLE)
    list(APPEND BAMBOO_CORE_SOURCES src/ime/macos_backend.mm)
endif()

# ── Animations (clips embedded from assets/anim and components/*/anim) ──────
bamboo_scan_anims(BAMBOO_ANIM_TABLE)

# ── Shader surfaces, post effects, scenes and built-in GPU WGSL ────────────
bamboo_scan_shader_assets(BAMBOO_GENERATED_ASSET_SOURCE)
list(APPEND BAMBOO_CORE_SOURCES "${BAMBOO_GENERATED_ASSET_SOURCE}")

# ── Library ─────────────────────────────────────────────────────────────────
# Hot reload needs the core to outlive app code. A shared core is what lets the
# host and a module share one registry, one frame and one ABI check; a static
# core keeps the plain, single-binary build for embedding.
# BamboUI always builds one shared object: libbamboo.so. Everything it needs
# (Dawn, GLFW, HarfBuzz, FreeType, the glyph atlas and the font) lives inside,
# so an application only compiles with -I<prefix>/include -L<prefix>/lib -lbamboo.
option(BAMBOO_SHARED "Kept for compatibility: BamboUI always builds shared" ON)
set(BAMBOO_LIBRARY_TYPE SHARED)
add_library(bamboo ${BAMBOO_LIBRARY_TYPE} ${BAMBOO_CORE_SOURCES} ${BAMBOO_COMPONENT_SOURCES}
                          ${BAMBOO_COMPONENT_TABLE} ${BAMBOO_ANIM_TABLE}
                          ${BAMBOO_EMBEDDED_SOURCES})
add_library(BambooUI::bamboo ALIAS bamboo)
add_dependencies(bamboo bamboo_spirv_header bamboo_baked_glyphs bamboo_embedded_assets)
if(BAMBOO_NATIVE_WINDOWS)
    target_compile_definitions(bamboo PRIVATE BAMBOO_EMBEDDED_RESOURCES=1)
    set_target_properties(bamboo PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
    # Dawn's D3D12 backend loads DXC/FXC at runtime (dxcompiler.dll, dxil.dll,
    # d3dcompiler_47.dll). Copy them from the Windows SDK next to bamboo.dll so
    # examples run outside a Developer Command Prompt too.
    set(_bamboo_dxc_dir "")
    if(DEFINED ENV{WindowsSdkDir} AND DEFINED ENV{WindowsSDKVersion})
        set(_bamboo_sdk_candidate "$ENV{WindowsSdkDir}bin/$ENV{WindowsSDKVersion}x64")
        if(EXISTS "${_bamboo_sdk_candidate}/dxcompiler.dll")
            set(_bamboo_dxc_dir "${_bamboo_sdk_candidate}")
        endif()
    endif()
    if(_bamboo_dxc_dir STREQUAL "" AND DEFINED CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION)
        set(_bamboo_sdk_candidate
            "$ENV{ProgramFiles(x86)}/Windows Kits/10/bin/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/x64")
        if(EXISTS "${_bamboo_sdk_candidate}/dxcompiler.dll")
            set(_bamboo_dxc_dir "${_bamboo_sdk_candidate}")
        endif()
    endif()
    if(_bamboo_dxc_dir STREQUAL "")
        file(GLOB _bamboo_sdk_dirs "C:/Program Files (x86)/Windows Kits/10/bin/*/x64")
        list(SORT _bamboo_sdk_dirs)
        list(REVERSE _bamboo_sdk_dirs)
        foreach(_dir IN LISTS _bamboo_sdk_dirs)
            if(EXISTS "${_dir}/dxcompiler.dll")
                set(_bamboo_dxc_dir "${_dir}")
                break()
            endif()
        endforeach()
    endif()
    if(NOT _bamboo_dxc_dir STREQUAL "")
        foreach(_dll IN ITEMS dxcompiler.dll dxil.dll d3dcompiler_47.dll)
            if(EXISTS "${_bamboo_dxc_dir}/${_dll}")
                add_custom_command(TARGET bamboo POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        "${_bamboo_dxc_dir}/${_dll}"
                        "$<TARGET_FILE_DIR:bamboo>/${_dll}"
                    COMMENT "Copying ${_dll} next to bamboo.dll")
            endif()
        endforeach()
    else()
        message(WARNING
            "Windows SDK dxcompiler.dll not found; Dawn D3D12 needs dxcompiler.dll, dxil.dll and d3dcompiler_47.dll on PATH or next to the executable")
    endif()
endif()
if(CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC" AND NOT BAMBOO_NATIVE_WINDOWS)
    set(_bamboo_imp_prefix "$")
    target_link_options(bamboo PRIVATE "-Wl,/alternatename:${_bamboo_imp_prefix}__imp_icudt79_dat=icudt79_dat")
    # No BAMBOO_API annotations exist: export the whole surface (the
    # .so does the same on Linux). Fine for this port stage; a curated
    # .def can replace it before any public Windows release.
    # Tracked export list, regenerated from the objects' T symbols whenever
    # the public surface changes.
    target_link_options(bamboo PRIVATE
        "-Wl,/def:${CMAKE_CURRENT_SOURCE_DIR}/cmake/bamboo_exports_msvc.def")
endif()
if(CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC" AND NOT BAMBOO_NATIVE_WINDOWS)
    target_link_libraries(bamboo PRIVATE ICU::uc ICU::i18n)
elseif(BAMBOO_NATIVE_WINDOWS)
    target_link_libraries(bamboo PRIVATE ICU::uc ICU::i18n ICU::data)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Compile against ICU headers but load libicuuc lazily with dlopen only for
    # complex-script line breaking/bidi/cell widths. Basic Latin UI code never
    # maps ICU (and libicudata) at startup.
    if(ICU_INCLUDE_DIRS)
        target_include_directories(bamboo PRIVATE ${ICU_INCLUDE_DIRS})
    else()
        get_target_property(_bamboo_icu_inc PkgConfig::ICU INTERFACE_INCLUDE_DIRECTORIES)
        if(_bamboo_icu_inc)
            target_include_directories(bamboo PRIVATE ${_bamboo_icu_inc})
        endif()
    endif()
    target_compile_definitions(bamboo PRIVATE BAMBOO_ICU_DYNAMIC=1)
    message(STATUS "Text: ICU loaded lazily at runtime (libicuuc not in DT_NEEDED)")
else()
    target_link_libraries(bamboo PRIVATE PkgConfig::ICU)
endif()

# `cmake --build build --target bench` runs the startup/CPU/RAM/GPU layer.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_custom_target(bench
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/bench.py
                --bin-dir ${CMAKE_CURRENT_BINARY_DIR}
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "Benchmarking startup, CPU, RAM and GPU")
endif()
set_target_properties(bamboo PROPERTIES POSITION_INDEPENDENT_CODE ON)

# Drop unused functions/data at link time and (opt-in) LTO: the shipped
# .so carries every component, and dead sections only cost resident pages.
option(BAMBOO_GC_SECTIONS "Link libbamboo with --gc-sections" ON)
if(BAMBOO_GC_SECTIONS)
    if(BAMBOO_NATIVE_WINDOWS)
        target_compile_options(bamboo PRIVATE /Gy)
        target_link_options(bamboo PRIVATE /OPT:REF /OPT:ICF)
    else()
        target_compile_options(bamboo PRIVATE -ffunction-sections -fdata-sections)
        target_link_options(bamboo PRIVATE -Wl,--gc-sections)
    endif()
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Curated public ABI: hides Dawn/Tint/SPIRV-Tools/Abseil/HarfBuzz/
    # FreeType/GLFW/tree-sitter/libvterm and C++ runtime symbols from the
    # dynamic symbol table while keeping bamboo, its C API and Dawn's C API.
    target_link_options(bamboo PRIVATE
        "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/cmake/bamboo_exports_linux.map")
    set_property(TARGET bamboo APPEND PROPERTY LINK_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/bamboo_exports_linux.map")
    option(BAMBOO_STRIP_RELEASE "Strip non-public symbols from Release libbamboo.so" ON)
    if(BAMBOO_STRIP_RELEASE AND CMAKE_BUILD_TYPE MATCHES "^(Release|MinSizeRel)$")
        target_link_options(bamboo PRIVATE "-Wl,--strip-all")
    endif()
endif()
option(BAMBOO_LTO "Build libbamboo with link-time optimization" OFF)
if(BAMBOO_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT _bamboo_lto_ok OUTPUT _bamboo_lto_log)
    if(_bamboo_lto_ok)
        set_target_properties(bamboo PROPERTIES INTERPROCEDURAL_OPTIMIZATION ON)
    else()
        message(WARNING "BAMBOO_LTO requested but IPO not supported: ${_bamboo_lto_log}")
    endif()
endif()

target_include_directories(bamboo
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${BAMBOO_GENERATED_DIR}>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nanosvg
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb
)

if(TARGET harfbuzz)
    set(BAMBOO_HARFBUZZ bamboo_vendored_harfbuzz)
    add_library(${BAMBOO_HARFBUZZ} ALIAS harfbuzz)
else()
    set(BAMBOO_HARFBUZZ PkgConfig::HARFBUZZ)
endif()

if(TARGET freetype)
    set(BAMBOO_FREETYPE freetype)
else()
    set(BAMBOO_FREETYPE PkgConfig::FREETYPE2)
endif()

target_link_libraries(bamboo
    PRIVATE
        bamboo_desktop_core
        bamboo_dawn
        PkgConfig::GLFW3
        ${BAMBOO_HARFBUZZ}
        ${BAMBOO_FREETYPE}
        Threads::Threads
        ${CMAKE_DL_LIBS}
)
if(WIN32)
    # SetCurrentProcessExplicitAppUserModelID (src/platform/desktop/win32.cpp)
    # and DwmSetWindowAttribute/DwmFlush (cloaked first frame).
    target_link_libraries(bamboo PRIVATE shell32 dwmapi)
endif()
if(BAMBOO_NATIVE_WINDOWS)
    target_link_libraries(bamboo PRIVATE user32 gdi32 advapi32 ole32)
endif()
if(APPLE)
    find_library(BAMBOO_COCOA_FRAMEWORK Cocoa REQUIRED)
    find_library(BAMBOO_METAL_FRAMEWORK Metal REQUIRED)
    find_library(BAMBOO_QUARTZCORE_FRAMEWORK QuartzCore REQUIRED)
    target_link_libraries(bamboo PRIVATE
        ${BAMBOO_COCOA_FRAMEWORK}
        ${BAMBOO_METAL_FRAMEWORK}
        ${BAMBOO_QUARTZCORE_FRAMEWORK})
endif()

# Optional IBus backend dependency: gio-2.0 provides GDBus. Without it the
# rest of the IME module still compiles and the IBus backend reports
# "unavailable" with a clear error at start().
option(BAMBOO_IME_IBUS "Build the Linux IBus D-Bus backend when gio-2.0 is available" ON)
if(WIN32 OR APPLE)
    message(STATUS "IME: IBus backend disabled (Linux-only backend)")
elseif(BAMBOO_IME_IBUS)
    pkg_check_modules(BAMBOO_GIO QUIET IMPORTED_TARGET gio-2.0)
    if(BAMBOO_GIO_FOUND)
        # Headers are used at compile time; libgio is dlopen'ed only when the
        # IBus backend is actually used, so it is not a DT_NEEDED at startup.
        if(BAMBOO_GIO_INCLUDE_DIRS)
            target_include_directories(bamboo PRIVATE ${BAMBOO_GIO_INCLUDE_DIRS})
        else()
            get_target_property(_bamboo_gio_inc PkgConfig::BAMBOO_GIO INTERFACE_INCLUDE_DIRECTORIES)
            if(_bamboo_gio_inc)
                target_include_directories(bamboo PRIVATE ${_bamboo_gio_inc})
            endif()
        endif()
        target_compile_definitions(bamboo PRIVATE BAMBOO_HAVE_IBUS=1)
        message(STATUS "IME: IBus backend enabled (gio-2.0 loaded lazily at runtime)")
    else()
        message(STATUS "IME: IBus backend disabled (gio-2.0 not found)")
    endif()
else()
    message(STATUS "IME: IBus backend disabled (BAMBOO_IME_IBUS=OFF)")
endif()

# Optional Linux file chooser backend: the XDG Desktop Portal is driven over
# GDBus via gio-2.0. This check is independent of IBus (BAMBOO_IME_IBUS=OFF must
# keep the portal working) and never runs on Windows or macOS.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    pkg_check_modules(BAMBOO_FILEPORTAL_GIO QUIET IMPORTED_TARGET gio-2.0)
    if(BAMBOO_FILEPORTAL_GIO_FOUND)
        if(BAMBOO_FILEPORTAL_GIO_INCLUDE_DIRS)
            target_include_directories(bamboo PRIVATE ${BAMBOO_FILEPORTAL_GIO_INCLUDE_DIRS})
        else()
            get_target_property(_bamboo_portal_inc PkgConfig::BAMBOO_FILEPORTAL_GIO INTERFACE_INCLUDE_DIRECTORIES)
            if(_bamboo_portal_inc)
                target_include_directories(bamboo PRIVATE ${_bamboo_portal_inc})
            endif()
        endif()
        target_compile_definitions(bamboo PRIVATE BAMBOO_HAVE_GIO=1)
        message(STATUS "File portal: XDG Desktop Portal enabled (gio-2.0 loaded lazily at runtime)")
    else()
        message(STATUS "File portal: disabled (gio-2.0 not found)")
    endif()
endif()
if(WIN32)
    # IMM32 symbols used by src/ime/windows_backend.cpp.
    target_link_libraries(bamboo PRIVATE imm32)
endif()
# WebP/TIFF are optional decoders. Their distro archives are not PIC and each
# drags its own chain of non-PIC libraries, so a bundled libbamboo.so leaves
# them out: PNG/JPEG/SVG still work through the built-in decoders.
if(WEBP_FOUND AND NOT BAMBOO_VENDOR_DEPS)
    target_link_libraries(bamboo PRIVATE PkgConfig::WEBP)
    target_compile_definitions(bamboo PRIVATE BAMBOO_HAVE_WEBP)
    message(STATUS "Image format: WebP enabled")
endif()
if(TIFF_FOUND AND NOT BAMBOO_VENDOR_DEPS)
    target_link_libraries(bamboo PRIVATE PkgConfig::TIFF)
    target_compile_definitions(bamboo PRIVATE BAMBOO_HAVE_TIFF)
    message(STATUS "Image format: TIFF enabled")
endif()

# In-process compilation: the interpreter that turns a save into a re-parse of
# the declarations that changed, instead of a compiler run plus a link plus a
# dlopen. Optional — without the clang development files hot reload still goes
# through the build system, only slower.
if(BAMBOO_HOT_REPL_FOUND)
    target_compile_definitions(bamboo PRIVATE BAMBOO_HOT_REPL=1)
    target_include_directories(bamboo PRIVATE
        ${BAMBOO_LLVM_INCLUDE_DIR} ${BAMBOO_CLANG_INCLUDE_DIR})
    target_link_libraries(bamboo PRIVATE ${BAMBOO_CLANG_CPP_LIB} ${BAMBOO_LLVM_LIB})
endif()

if(BAMBOO_NATIVE_WINDOWS)
    target_compile_options(bamboo PRIVATE /W3)
else()
    target_compile_options(bamboo PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

option(BAMBOO_BUILD_DEVELOPER_TARGETS
       "Build BamboUI examples, devtools and tests (turn off when consuming as a subproject)"
       ON)
if(BAMBOO_BUILD_DEVELOPER_TARGETS)

# ── Examples ────────────────────────────────────────────────────────────────
# Every file is app code: main.cpp describes the window and the theme, view.cpp
# is the frame around the cards, and each card is its own translation unit.
# BambooHot builds all of them into one reloadable module, so a save only
# recompiles the file that changed.
set(BAMBOO_TEXT_APP_SOURCES
    examples/text/main.cpp
    examples/text/view.cpp
    examples/text/cards/card.cpp
    examples/text/cards/media.cpp
    examples/text/cards/inputs.cpp
    examples/text/cards/sliders.cpp
    examples/text/cards/buttons.cpp
    examples/text/cards/panel.cpp
    examples/text/cards/splits.cpp
    examples/text/cards/shapes.cpp
    examples/text/cards/checkbox.cpp
    examples/text/cards/switch.cpp
    examples/text/cards/contextmenu.cpp
    examples/text/cards/shadows.cpp
    examples/text/cards/icons.cpp
    examples/text/cards/lift.cpp
    examples/text/cards/colorpicker.cpp
    examples/text/cards/overlay.cpp
    examples/text/cards/dragdrop.cpp
    examples/text/cards/liquid_glass.cpp
    examples/text/cards/liquid_glass_sliders.cpp
    examples/text/cards/markdown.cpp
    examples/text/cards/code_editor.cpp
    examples/text/cards/terminal.cpp
    examples/text/cards/grain.cpp
    examples/text/cards/border_beam.cpp
    examples/text/cards/vibrancy.cpp)

add_executable(bamboo_text_example ${BAMBOO_TEXT_APP_SOURCES})
target_link_libraries(bamboo_text_example PRIVATE bamboo)
target_include_directories(bamboo_text_example PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/text")
bamboo_hot_enable(bamboo_text_example
    VIEW_SOURCES ${BAMBOO_TEXT_APP_SOURCES}
    # The framework headers and the generated icon package dominate a parse;
    # precompiling them once removes them from every save.
    PCH_HEADERS <bamboo/bamboo.hpp>
                <bamboo/components/icon/IconApi.hpp>
                <bamboo/components/resize/ResizeApi.hpp>
                <bamboo/components/slider/SliderApi.hpp>
                <bamboo/components/tooltip/TooltipApi.hpp>
                <node_modules/@proicons/react>)

add_custom_command(TARGET bamboo_text_example POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/assets"
        "$<TARGET_FILE_DIR:bamboo_text_example>/assets"
    COMMENT "Copying BamboUI assets")

# ── Wise port (hot reload) ────────────────────────────────────────────────
# The generated page is a normal view source. Pass -DBAMBOO_WISE_PAGE=<file>
# pointing at the file the porter writes to get F5 reloads while iterating.
set(BAMBOO_WISE_PAGE "" CACHE FILEPATH
    "Optional generated page_port.cpp for the Wise hot-reload example")
if(BAMBOO_HOT AND EXISTS "${BAMBOO_WISE_PAGE}")
    add_executable(bamboo_wise_port
        examples/wise_port/main.cpp
        "${BAMBOO_WISE_PAGE}")
    target_link_libraries(bamboo_wise_port PRIVATE bamboo)
    target_include_directories(bamboo_wise_port PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/examples/wise_port")
    bamboo_hot_enable(bamboo_wise_port
        VIEW_SOURCES examples/wise_port/main.cpp "${BAMBOO_WISE_PAGE}"
        PCH_HEADERS <bamboo/bamboo.hpp>)
endif()

# ── Discord example ────────────────────────────────────────────────────────
# Same pattern as the text example: main.cpp is the window, view.cpp composes
# the columns, and each column is its own translation unit. ui.cpp holds the
# palette, icons, host-state lookups and demo data shared by all of them.
set(BAMBOO_DISCORD_APP_SOURCES
    examples/discord_example/main.cpp
    examples/discord_example/view.cpp
    examples/discord_example/ui.cpp
    examples/discord_example/servers.cpp
    examples/discord_example/channels.cpp
    examples/discord_example/chat.cpp
    examples/discord_example/friends.cpp
    examples/discord_example/call.cpp)

add_executable(bamboo_discord_example ${BAMBOO_DISCORD_APP_SOURCES})
target_link_libraries(bamboo_discord_example PRIVATE bamboo)
target_include_directories(bamboo_discord_example PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/discord_example")

add_custom_command(TARGET bamboo_discord_example POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/assets"
        "$<TARGET_FILE_DIR:bamboo_discord_example>/assets"
    COMMENT "Copying BamboUI assets")

# ── Border resize example ──────────────────────────────────────────────────
set(BAMBOO_BORDER_RESIZE_APP_SOURCES
    examples/border_resize/main.cpp
    examples/border_resize/view.cpp)

add_executable(bamboo_border_resize_example ${BAMBOO_BORDER_RESIZE_APP_SOURCES})
target_link_libraries(bamboo_border_resize_example PRIVATE bamboo)
target_include_directories(bamboo_border_resize_example PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/border_resize")

add_custom_command(TARGET bamboo_border_resize_example POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/assets"
        "$<TARGET_FILE_DIR:bamboo_border_resize_example>/assets"
    COMMENT "Copying BamboUI assets")

# ── Random dashboard benchmark scene (paired with GPUI) ─────────────────
add_executable(bamboo_random_bench_example
    examples/random_bench/main.cpp
    examples/random_bench/view.cpp)
target_link_libraries(bamboo_random_bench_example PRIVATE bamboo)
target_include_directories(bamboo_random_bench_example PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/random_bench")
add_custom_command(TARGET bamboo_random_bench_example POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/assets"
        "$<TARGET_FILE_DIR:bamboo_random_bench_example>/assets"
    COMMENT "Copying BamboUI assets")

# ── Deep tree benchmark scene (paired with egui/iced/GPUI/Rune) ──────────
add_executable(bamboo_deep_tree_bench_example
    examples/deep_tree_bench/main.cpp
    examples/deep_tree_bench/view.cpp)
target_link_libraries(bamboo_deep_tree_bench_example PRIVATE bamboo)
target_include_directories(bamboo_deep_tree_bench_example PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/deep_tree_bench")
add_custom_command(TARGET bamboo_deep_tree_bench_example POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/assets"
        "$<TARGET_FILE_DIR:bamboo_deep_tree_bench_example>/assets"
    COMMENT "Copying BamboUI assets")

# ── Deterministic benchmark scenes (BamboBench suites) ───────────────────
# One binary with deterministic scenes (empty/cards/text/rows/editor/mixed/
# modal/blur/hover/stress) driven by BAMBOO_SCENE. tools/bambobench.py runs it
# and reads the per-frame trace added to the bench layer.
add_executable(bamboo_bench_scene examples/bench_scene/main.cpp)
target_link_libraries(bamboo_bench_scene PRIVATE bamboo)
add_custom_command(TARGET bamboo_bench_scene POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/assets"
        "$<TARGET_FILE_DIR:bamboo_bench_scene>/assets"
    COMMENT "Copying BamboUI assets")

# ── Snake example (playable game with public APIs) ───────────────────────
add_executable(bamboo_dynamic_texture_example
    examples/dynamic_texture/main.cpp
    examples/dynamic_texture/view.cpp)
target_link_libraries(bamboo_dynamic_texture_example PRIVATE bamboo)
target_include_directories(bamboo_dynamic_texture_example PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/dynamic_texture")
add_custom_command(TARGET bamboo_dynamic_texture_example POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/assets"
        "$<TARGET_FILE_DIR:bamboo_dynamic_texture_example>/assets"
    COMMENT "Copying BamboUI assets")

add_executable(bamboo_snake_example
    examples/snake/main.cpp
    examples/snake/view.cpp)
target_link_libraries(bamboo_snake_example PRIVATE bamboo PkgConfig::GLFW3)
target_include_directories(bamboo_snake_example PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/snake")
add_custom_command(TARGET bamboo_snake_example POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/assets"
        "$<TARGET_FILE_DIR:bamboo_snake_example>/assets"
    COMMENT "Copying BamboUI assets")

# ── Font test harness (Google Fonts + emoji verification) ────────────────
add_executable(bamboo_font_test_example
    examples/font_test/main.cpp
    examples/font_test/view.cpp)
target_link_libraries(bamboo_font_test_example PRIVATE bamboo)
target_include_directories(bamboo_font_test_example PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/font_test")

add_custom_command(TARGET bamboo_font_test_example POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/assets"
        "$<TARGET_FILE_DIR:bamboo_font_test_example>/assets"
    COMMENT "Copying BamboUI assets")

# ── Effects Lab (heavy stress example, all components) ─────────────────────
add_executable(bamboo_effects_lab_example
    examples/effects_lab/main.cpp
    examples/effects_lab/view.cpp)
target_link_libraries(bamboo_effects_lab_example PRIVATE bamboo)
target_include_directories(bamboo_effects_lab_example PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/effects_lab")
add_custom_command(TARGET bamboo_effects_lab_example POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/assets"
        "$<TARGET_FILE_DIR:bamboo_effects_lab_example>/assets"
    COMMENT "Copying BamboUI assets")

# ── Animation gallery (all clips, data-driven) ─────────────────────────────
add_executable(bamboo_anim_gallery_example
    examples/anim_gallery/main.cpp
    examples/anim_gallery/view.cpp)
target_link_libraries(bamboo_anim_gallery_example PRIVATE bamboo)
target_include_directories(bamboo_anim_gallery_example PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/anim_gallery")
add_custom_command(TARGET bamboo_anim_gallery_example POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/assets"
        "$<TARGET_FILE_DIR:bamboo_anim_gallery_example>/assets"
    COMMENT "Copying BamboUI assets")

# ── GPU / Canvas2D / Scene3D / effects / ported components showcase ────────
add_executable(bamboo_gpu_showcase_example
    examples/gpu_showcase/main.cpp
    examples/gpu_showcase/view.cpp)
target_link_libraries(bamboo_gpu_showcase_example PRIVATE bamboo)
target_include_directories(bamboo_gpu_showcase_example PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/gpu_showcase")
add_custom_command(TARGET bamboo_gpu_showcase_example POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/assets"
        "$<TARGET_FILE_DIR:bamboo_gpu_showcase_example>/assets"
    COMMENT "Copying BamboUI assets")

# ── FolioRenderer: 1:1 pixel-measured visual replica of the reference capture ──
add_executable(bamboo_foliorenderer_example
    examples/foliorenderer/main.cpp
    examples/foliorenderer/view.cpp)
target_link_libraries(bamboo_foliorenderer_example PRIVATE bamboo)
target_include_directories(bamboo_foliorenderer_example PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/foliorenderer")
target_compile_definitions(bamboo_foliorenderer_example PRIVATE
    BAMBOO_FOLIO_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/examples/foliorenderer")
add_custom_command(TARGET bamboo_foliorenderer_example POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/examples/foliorenderer/assets"
        "$<TARGET_FILE_DIR:bamboo_foliorenderer_example>/folio_assets"
    COMMENT "Copying FolioRenderer assets")

# ── Demonstration apps (10 small applications exercising most of BamboUI) ──
set(BAMBOO_DEMOSTRATION_APPS
    mesa
    safelight
    relay
    tempo
    folio
    draft
    edition
    marginalia
    platform
    blocks)
foreach(_demo IN LISTS BAMBOO_DEMOSTRATION_APPS)
    add_executable(bamboo_demo_${_demo}
        "examples/demostration/${_demo}/main.cpp")
    target_link_libraries(bamboo_demo_${_demo} PRIVATE bamboo PkgConfig::GLFW3)
    target_include_directories(bamboo_demo_${_demo} PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/examples/demostration")
    add_custom_command(TARGET bamboo_demo_${_demo} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/assets"
            "$<TARGET_FILE_DIR:bamboo_demo_${_demo}>/assets"
        COMMENT "Copying BamboUI assets")
endforeach()

# CSS -> schema v2 clip JSON converter (small CLI around the public API).
add_executable(bamboo_anim_css2json tools/anim_css2json.cpp)
target_link_libraries(bamboo_anim_css2json PRIVATE bamboo)

endif() # BAMBOO_BUILD_DEVELOPER_TARGETS

# ── Tree-sitter runtime + C++ grammar (ported from InnertaEngine) ──────────
set(BAMBOO_TREESITTER_ROOT "" CACHE PATH
    "Directory containing tree-sitter/ and tree-sitter-cpp/")
set(INNERTA_DEPS "" CACHE PATH
    "Optional InnertaEngine deps directory (legacy tree-sitter source)")
if(BAMBOO_TREESITTER_ROOT AND EXISTS "${BAMBOO_TREESITTER_ROOT}/tree-sitter/lib/src/lib.c")
    set(_bamboo_ts_dir "${BAMBOO_TREESITTER_ROOT}/tree-sitter")
    set(_bamboo_ts_cpp_dir "${BAMBOO_TREESITTER_ROOT}/tree-sitter-cpp")
elseif(INNERTA_DEPS AND EXISTS "${INNERTA_DEPS}/tree-sitter/lib/src/lib.c")
    set(_bamboo_ts_dir "${INNERTA_DEPS}/tree-sitter")
    set(_bamboo_ts_cpp_dir "${INNERTA_DEPS}/languages/tree-sitter-cpp")
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/tree-sitter/lib/src/lib.c" AND
       EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/tree-sitter-cpp/src/parser.c")
    set(_bamboo_ts_dir "${CMAKE_CURRENT_SOURCE_DIR}/third_party/tree-sitter")
    set(_bamboo_ts_cpp_dir "${CMAKE_CURRENT_SOURCE_DIR}/third_party/tree-sitter-cpp")
else()
    # Fetch the pinned tree-sitter runtime and C++ grammar into the build tree
    # so a clean checkout builds without an external InnertaEngine deps folder.
    set(_bamboo_ts_cache "${CMAKE_BINARY_DIR}/_deps/bamboo-tree-sitter")
    set(_bamboo_ts_cpp_cache "${CMAKE_BINARY_DIR}/_deps/bamboo-tree-sitter-cpp")
    file(GLOB _bamboo_ts_existing LIST_DIRECTORIES true "${_bamboo_ts_cache}/tree-sitter-*")
    if(NOT _bamboo_ts_existing)
        file(MAKE_DIRECTORY "${_bamboo_ts_cache}")
        file(DOWNLOAD "https://github.com/tree-sitter/tree-sitter/archive/refs/tags/v0.25.10.tar.gz"
            "${_bamboo_ts_cache}/tree-sitter.tar.gz" TIMEOUT 300)
        file(ARCHIVE_EXTRACT INPUT "${_bamboo_ts_cache}/tree-sitter.tar.gz"
            DESTINATION "${_bamboo_ts_cache}")
        file(GLOB _bamboo_ts_existing LIST_DIRECTORIES true "${_bamboo_ts_cache}/tree-sitter-*")
    endif()
    file(GLOB _bamboo_ts_cpp_existing LIST_DIRECTORIES true "${_bamboo_ts_cpp_cache}/tree-sitter-cpp-*")
    if(NOT _bamboo_ts_cpp_existing)
        file(MAKE_DIRECTORY "${_bamboo_ts_cpp_cache}")
        file(DOWNLOAD "https://github.com/tree-sitter/tree-sitter-cpp/archive/refs/tags/v0.23.4.tar.gz"
            "${_bamboo_ts_cpp_cache}/tree-sitter-cpp.tar.gz" TIMEOUT 300)
        file(ARCHIVE_EXTRACT INPUT "${_bamboo_ts_cpp_cache}/tree-sitter-cpp.tar.gz"
            DESTINATION "${_bamboo_ts_cpp_cache}")
        file(GLOB _bamboo_ts_cpp_existing LIST_DIRECTORIES true "${_bamboo_ts_cpp_cache}/tree-sitter-cpp-*")
    endif()
    if(NOT _bamboo_ts_existing OR NOT _bamboo_ts_cpp_existing)
        message(FATAL_ERROR
            "tree-sitter sources not found and automatic download failed")
    endif()
    list(GET _bamboo_ts_existing 0 _bamboo_ts_dir)
    list(GET _bamboo_ts_cpp_existing 0 _bamboo_ts_cpp_dir)
endif()
add_library(bamboo_treesitter STATIC
    ${_bamboo_ts_dir}/lib/src/lib.c
    ${_bamboo_ts_cpp_dir}/src/parser.c
    ${_bamboo_ts_cpp_dir}/src/scanner.c)
target_include_directories(bamboo_treesitter
    PUBLIC ${_bamboo_ts_dir}/lib/include
    PRIVATE ${_bamboo_ts_dir}/lib/src
            ${_bamboo_ts_cpp_dir}/src)
set_target_properties(bamboo_treesitter PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON POSITION_INDEPENDENT_CODE ON)
if(BAMBOO_NATIVE_WINDOWS)
    target_compile_options(bamboo_treesitter PRIVATE /w)
else()
    target_compile_options(bamboo_treesitter PRIVATE -Wno-unused-parameter -Wno-sign-compare -Wno-unused-but-set-variable)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(bamboo_treesitter PRIVATE -Wno-implicit-function-declaration)
    endif()
endif()
# The editor component parses in-process; grammars stay host-supplied.
target_link_libraries(bamboo PRIVATE bamboo_treesitter)

# ── libvterm (terminal parser, MIT; same 0.3.3 vendored by Innerta) ────────
add_library(bamboo_vterm STATIC
    third_party/libvterm/src/encoding.c
    third_party/libvterm/src/keyboard.c
    third_party/libvterm/src/mouse.c
    third_party/libvterm/src/parser.c
    third_party/libvterm/src/pen.c
    third_party/libvterm/src/screen.c
    third_party/libvterm/src/state.c
    third_party/libvterm/src/unicode.c
    third_party/libvterm/src/vterm.c)
target_include_directories(bamboo_vterm PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/libvterm/include)
set_target_properties(bamboo_vterm PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON POSITION_INDEPENDENT_CODE ON)
if(NOT CMAKE_C_COMPILER_ID MATCHES "MSVC")
    target_compile_options(bamboo_vterm PRIVATE -w)
endif()
target_link_libraries(bamboo PRIVATE bamboo_vterm)

# Google Fonts fetching (src/text/font_fetcher.cpp); optional at runtime.
# On Linux libssl/libcrypto are dlopen'ed on first network fetch instead of
# being DT_NEEDED at process start.
find_package(OpenSSL QUIET)
if(OpenSSL_FOUND)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_compile_definitions(bamboo PRIVATE
            BAMBOO_HAVE_OPENSSL=1 BAMBOO_OPENSSL_DYNAMIC=1)
        message(STATUS "Font fetch: OpenSSL loaded lazily at runtime (not in DT_NEEDED)")
    else()
        target_link_libraries(bamboo PRIVATE OpenSSL::SSL OpenSSL::Crypto)
        target_compile_definitions(bamboo PRIVATE BAMBOO_HAVE_OPENSSL=1)
    endif()
endif()

if(BAMBOO_BUILD_DEVELOPER_TARGETS)

# ── Layout system example ──────────────────────────────────────────────────
set(BAMBOO_LAYOUT_SYSTEM_APP_SOURCES
    examples/layout_system/app/main.cpp
    examples/layout_system/app/startup.cpp
    examples/layout_system/app/view.cpp
    examples/layout_system/layout/layout.cpp
    examples/layout_system/panel_header/header.cpp
    examples/layout_system/titlebar/titlebar.cpp
    examples/layout_system/ui/ui.cpp
    examples/layout_system/panels/welcome.cpp
    examples/layout_system/panels/explorer.cpp
    examples/layout_system/panels/chat.cpp
    examples/layout_system/panels/search.cpp
    examples/layout_system/panels/notes.cpp
    examples/layout_system/features/context_menu/context_menu.cpp
    examples/layout_system/features/settings/settings.cpp
    examples/layout_system/features/settings/sections/appearance.cpp
    examples/layout_system/features/tabs/store.cpp
    examples/layout_system/features/tabs/strip.cpp
    examples/layout_system/features/tabs/container.cpp
    examples/layout_system/features/file_explorer/types.cpp
    examples/layout_system/features/file_explorer/api.cpp
    examples/layout_system/features/file_explorer/view.cpp
    examples/layout_system/features/code_editor/custom_syntax.cpp
    examples/layout_system/features/workspaces/store.cpp
    examples/layout_system/features/workspaces/titlebar_widget.cpp
    examples/layout_system/features/workspaces/types.hpp
    examples/layout_system/features/storage/storage.cpp
    examples/layout_system/extensions/manifest.cpp
    examples/layout_system/extensions/types/index.cpp
    examples/layout_system/extensions/types/registry.cpp
    examples/layout_system/extensions/types/themes/schema.cpp
    examples/layout_system/extensions/types/themes/logic.cpp
    examples/layout_system/extensions/types/themes/store.cpp
    examples/layout_system/extensions/types/themes/api.cpp
    examples/layout_system/extensions/types/themes/bootstrap.cpp
    examples/layout_system/extensions/types/file_icons/schema.cpp
    examples/layout_system/extensions/types/file_icons/logic.cpp
    examples/layout_system/extensions/types/file_icons/api.cpp
    examples/layout_system/extensions/types/file_icons/store.cpp
    examples/layout_system/extensions/types/file_icons/bootstrap.cpp
    examples/layout_system/extensions/loader/resolve.cpp
    examples/layout_system/extensions/loader/builtin.cpp
    examples/layout_system/extensions/loader/externals.cpp)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/examples/layout_system/app/main.cpp")
add_executable(bamboo_layout_system_example ${BAMBOO_LAYOUT_SYSTEM_APP_SOURCES})
target_link_libraries(bamboo_layout_system_example PRIVATE bamboo bamboo_treesitter)
target_include_directories(bamboo_layout_system_example PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/examples/layout_system")

if(TARGET bamboo_layout_system_example)
if(TARGET bamboo_layout_system_example)
add_custom_command(TARGET bamboo_layout_system_example POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/assets"
        "$<TARGET_FILE_DIR:bamboo_layout_system_example>/assets"
    COMMENT "Copying BamboUI assets")
endif()
endif()

add_custom_command(TARGET bamboo_layout_system_example POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/examples/layout_system/extensions/builtin"
        "$<TARGET_FILE_DIR:bamboo_layout_system_example>/extensions/builtin"
    COMMENT "Copying builtin extensions")
endif()

# ── IconProbe (app identity + window icon test bench) ───────────────────────
add_executable(bamboo_icon_probe_example examples/icon_probe/main.cpp)
target_link_libraries(bamboo_icon_probe_example PRIVATE bamboo)
target_compile_definitions(bamboo_icon_probe_example PRIVATE
    BAMBOO_ICON_PROBE_ASSETS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/examples/icon_probe/assets")
bamboo_app_metadata(bamboo_icon_probe_example
    MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/examples/icon_probe/assets/app.bamboo.json"
    EMBED_RUNTIME_IDENTITY)
add_custom_command(TARGET bamboo_icon_probe_example POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/examples/icon_probe/assets"
        "$<TARGET_FILE_DIR:bamboo_icon_probe_example>/assets"
    COMMENT "Copying IconProbe assets")

# ── Devtools ────────────────────────────────────────────────────────────────────────────────
# The inspector is its own app: a separate process the core spawns on demand
# and feeds with the tree it just laid out. It links the same library and the
# same components as any other BamboUI window.
add_executable(bamboo_devtools
    apps/devtools/main.cpp
    apps/devtools/view.cpp
    apps/devtools/client.cpp)
target_link_libraries(bamboo_devtools PRIVATE bamboo)
target_include_directories(bamboo_devtools PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_custom_command(TARGET bamboo_devtools POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/assets"
        "$<TARGET_FILE_DIR:bamboo_devtools>/assets"
    COMMENT "Copying BamboUI assets")

# ── Tests ───────────────────────────────────────────────────────────────────
enable_testing()
add_executable(bamboo_tests tests/text_break_test.cpp)
target_link_libraries(bamboo_tests PRIVATE bamboo)
# The link hit-box test exercises the internal layout pass directly.
target_include_directories(bamboo_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME text_break COMMAND bamboo_tests)

# Backdrop effects without a GPU: hover mixing, registry syntax, Element API.
add_executable(bamboo_effects_tests tests/effects_test.cpp)
target_link_libraries(bamboo_effects_tests PRIVATE bamboo)
add_test(NAME effects COMMAND bamboo_effects_tests)

# Retained scene, dirty classification, incremental layout and live bindings.
add_executable(bamboo_retained_tests tests/retained_test.cpp)
target_link_libraries(bamboo_retained_tests PRIVATE bamboo)
target_include_directories(bamboo_retained_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME retained COMMAND bamboo_retained_tests)

# Per-node cursor control: forced and disabled shapes, inheritance, hiding.
add_executable(bamboo_cursor_tests tests/cursor_test.cpp)
target_link_libraries(bamboo_cursor_tests PRIVATE bamboo)
target_include_directories(bamboo_cursor_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME cursor COMMAND bamboo_cursor_tests)

# Window size limits: pure clamp/normalization logic (no GLFW window).
add_executable(bamboo_window_limits_tests tests/window_limits_test.cpp)
target_link_libraries(bamboo_window_limits_tests PRIVATE bamboo)
add_test(NAME window_limits COMMAND bamboo_window_limits_tests)

# The shared library must not interpose C++ runtime symbols (ELF/Mach-O only).
if(UNIX)
    add_executable(bamboo_runtime_symbols_tests tests/runtime_symbols_test.cpp)
    target_link_libraries(bamboo_runtime_symbols_tests PRIVATE bamboo)
    add_test(NAME runtime_symbols COMMAND bamboo_runtime_symbols_tests)
endif()

# Markdown: parser, utilities, streaming and the headless renderer.
add_executable(bamboo_markdown_tests tests/markdown_test.cpp)
target_link_libraries(bamboo_markdown_tests PRIVATE bamboo)
target_include_directories(bamboo_markdown_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME markdown COMMAND bamboo_markdown_tests)

# Extended markdown: offsets/tabs, tables, details, entities, extensions,
# streaming differential, editing transactions, export/search/security.
add_executable(bamboo_markdown_extended_tests tests/markdown_extended_test.cpp)
target_link_libraries(bamboo_markdown_extended_tests PRIVATE bamboo)
target_include_directories(bamboo_markdown_extended_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME markdown_extended COMMAND bamboo_markdown_extended_tests)

# Headless markdown UI: runs, images/SVG/loader, math, virtualization, editing.
add_executable(bamboo_markdown_ui_tests tests/markdown_ui_test.cpp)
target_link_libraries(bamboo_markdown_ui_tests PRIVATE bamboo)
target_include_directories(bamboo_markdown_ui_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME markdown_ui COMMAND bamboo_markdown_ui_tests)

# Self-contained CommonMark/GFM/Obsidian conformance corpus.
add_executable(bamboo_markdown_conformance_tests tests/markdown_conformance_test.cpp)
target_link_libraries(bamboo_markdown_conformance_tests PRIVATE bamboo)
target_include_directories(bamboo_markdown_conformance_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME markdown_conformance COMMAND bamboo_markdown_conformance_tests)

# Deterministic fuzz/stress harness (ASAN-friendly).
add_executable(bamboo_markdown_fuzz_tests tests/markdown_fuzz_test.cpp)
target_link_libraries(bamboo_markdown_fuzz_tests PRIVATE bamboo)
target_include_directories(bamboo_markdown_fuzz_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME markdown_fuzz COMMAND bamboo_markdown_fuzz_tests)

# Terminal: cell-mode text layout, libvterm grid, PTY spawn and grid -> runs.
add_executable(bamboo_terminal_tests tests/terminal_test.cpp)
target_link_libraries(bamboo_terminal_tests PRIVATE bamboo)
target_include_directories(bamboo_terminal_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/libvterm/include)
add_test(NAME terminal COMMAND bamboo_terminal_tests)

# Layout engine suite: CSS-compatible shrink, wrap/grid, absolute/relative
# boxes, aspect-ratio, auto margins, fit-content, measure memo and dirty
# subtree relayout.
add_executable(bamboo_layout_tests tests/layout_test.cpp)
target_link_libraries(bamboo_layout_tests PRIVATE bamboo)
target_include_directories(bamboo_layout_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME layout COMMAND bamboo_layout_tests)

# Layout microbenchmark (P2.1): heap allocations/bytes and wall time per
# layout::compute() pass on a deterministic container tree.
add_executable(bamboo_layout_bench tests/layout_bench.cpp)
target_link_libraries(bamboo_layout_bench PRIVATE bamboo)
target_include_directories(bamboo_layout_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

# CSS layout-animation microbenchmark: sampling + incremental relayout cost
# and allocations per pass compared with full layout and no-op relayout.
add_executable(bamboo_layout_anim_bench tests/layout_anim_bench.cpp)
target_link_libraries(bamboo_layout_anim_bench PRIVATE bamboo)
target_include_directories(bamboo_layout_anim_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

# Code editor decorations: whitespace markers and their modes.
add_executable(bamboo_code_editor_tests tests/code_editor_test.cpp)
target_link_libraries(bamboo_code_editor_tests PRIVATE bamboo bamboo_treesitter)
add_test(NAME code_editor COMMAND bamboo_code_editor_tests)

# Compiles real modules at run time, edits the source, recompiles and swaps:
# the same path the window takes when a view is saved.
# Animation clips, easings, manifest wiring and deterministic playback.
add_executable(bamboo_anim_tests tests/anim_test.cpp)
target_link_libraries(bamboo_anim_tests PRIVATE bamboo)
target_include_directories(bamboo_anim_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(bamboo_anim_tests PRIVATE
    BAMBOO_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME anim COMMAND bamboo_anim_tests)

add_executable(bamboo_anim_css_tests tests/anim_css_test.cpp)
target_link_libraries(bamboo_anim_css_tests PRIVATE bamboo)
target_include_directories(bamboo_anim_css_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(bamboo_anim_css_tests PRIVATE
    BAMBOO_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME css_anim COMMAND bamboo_anim_css_tests)

# CSS phase 2: layout channels, auto sizes, FLIP, general transitions, events,
# scroll timelines, filters, clip-path, gradients and 3D transforms.
add_executable(bamboo_css_runtime_tests tests/css_runtime_test.cpp)
target_link_libraries(bamboo_css_runtime_tests PRIVATE bamboo)
target_include_directories(bamboo_css_runtime_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(bamboo_css_runtime_tests PRIVATE
    BAMBOO_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME css_runtime COMMAND bamboo_css_runtime_tests)

# Steady-state CSS paint sampling and motion polling: zero allocations and
# compact retained Node footprint.
add_executable(bamboo_perf_pacing_tests tests/perf_pacing_test.cpp)
target_link_libraries(bamboo_perf_pacing_tests PRIVATE bamboo)
target_include_directories(bamboo_perf_pacing_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(bamboo_perf_pacing_tests PRIVATE
    BAMBOO_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME perf_pacing COMMAND bamboo_perf_pacing_tests)

add_executable(bamboo_hot_tests tests/hot_reload_test.cpp)
target_link_libraries(bamboo_hot_tests PRIVATE bamboo)
target_include_directories(bamboo_hot_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(bamboo_hot_tests PRIVATE
    BAMBOO_TEST_COMPILER="${CMAKE_CXX_COMPILER}"
    BAMBOO_TEST_INCLUDE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/include"
    BAMBOO_TEST_GENERATED_DIR="${BAMBOO_GENERATED_DIR}"
    BAMBOO_TEST_MODULE_DIR="${CMAKE_CURRENT_BINARY_DIR}/tests/hot"
    BAMBOO_TEST_LIBRARY_DIR="$<TARGET_FILE_DIR:bamboo>"
    BAMBOO_TEST_BUILD_DIR="${CMAKE_CURRENT_BINARY_DIR}")
if(BAMBOO_HOT)
    # The same live-reload path the window takes, driven against the real
    # example module: edit view.cpp, rebuild, swap, inspect the new tree.
    target_compile_definitions(bamboo_hot_tests PRIVATE
        BAMBOO_HOT_EXAMPLE_MODULE="$<TARGET_FILE:bamboo_text_example_ui>"
        BAMBOO_HOT_EXAMPLE_TARGET="bamboo_text_example_ui"
        BAMBOO_HOT_EXAMPLE_VIEW="${CMAKE_CURRENT_SOURCE_DIR}/examples/text/view.cpp"
        BAMBOO_HOT_EXAMPLE_CARD="${CMAKE_CURRENT_SOURCE_DIR}/examples/text/cards/sliders.cpp"
        BAMBOO_HOT_EXAMPLE_MAIN="${CMAKE_CURRENT_SOURCE_DIR}/examples/text/main.cpp")
    # The same fast path the window uses: the generator's own tool, no wrapper.
    target_compile_definitions(bamboo_hot_tests PRIVATE
        BAMBOO_TEST_BUILD_TOOL="${CMAKE_MAKE_PROGRAM}")
    add_dependencies(bamboo_hot_tests bamboo_text_example_ui)
endif()
# The in-process path: opens a session against the example's real sources,
# edits one declaration and checks that only what changed was parsed, that the
# live view follows, and that a broken save rolls back instead of leaving a hole.
if(BAMBOO_HOT AND BAMBOO_HOT_REPL_FOUND)
    add_executable(bamboo_repl_tests tests/repl_reload_test.cpp)
    target_link_libraries(bamboo_repl_tests PRIVATE bamboo)
    target_include_directories(bamboo_repl_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(bamboo_repl_tests PRIVATE
        BAMBOO_REPL_MODULE="$<TARGET_FILE:bamboo_text_example_ui>"
        BAMBOO_REPL_EDIT="${CMAKE_CURRENT_SOURCE_DIR}/examples/text/cards/sliders.cpp"
        BAMBOO_REPL_VIEW="${CMAKE_CURRENT_SOURCE_DIR}/examples/text/view.cpp")
    add_dependencies(bamboo_repl_tests bamboo_text_example_ui)
    add_test(NAME repl_reload COMMAND bamboo_repl_tests)
endif()
add_test(NAME hot_reload COMMAND bamboo_hot_tests)

# GPU public layer: limits, WGSL diagnostics, pipeline cache, offscreen pass.
add_executable(bamboo_gpu_layer_tests tests/gpu_layer_test.cpp)
target_link_libraries(bamboo_gpu_layer_tests PRIVATE bamboo)
add_test(NAME gpu_layer COMMAND bamboo_gpu_layer_tests)

# Startup performance contract: CPU first-frame composition, lazy pipeline
# compilation and loader hygiene (hidden third-party symbols, lazy ICU/GIO/SSL).
add_executable(bamboo_startup_perf_tests tests/startup_perf_test.cpp)
target_link_libraries(bamboo_startup_perf_tests PRIVATE bamboo ${CMAKE_DL_LIBS})
target_include_directories(bamboo_startup_perf_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src ${BAMBOO_DAWN_ROOT}/include)
add_test(NAME startup_perf COMMAND bamboo_startup_perf_tests)

# Shader surface presets: schemas, uniforms, signatures, GPU WGSL compile.
add_executable(bamboo_shader_surface_tests tests/shader_surface_test.cpp)
target_link_libraries(bamboo_shader_surface_tests PRIVATE bamboo bamboo_dawn)
target_include_directories(bamboo_shader_surface_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME shader_surface COMMAND bamboo_shader_surface_tests)

# Shader surface state expansion: schema, runtime springs/events/time, GPU passes.
add_executable(bamboo_shader_surface_state_tests tests/shader_surface_state_test.cpp)
target_link_libraries(bamboo_shader_surface_state_tests PRIVATE bamboo bamboo_dawn)
target_include_directories(bamboo_shader_surface_state_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME shader_surface_state COMMAND bamboo_shader_surface_state_tests)

# Instanced analytic-AA shapes: public API, coverage readback, Canvas2D batch.
add_executable(bamboo_instanced_aa_tests tests/instanced_aa_test.cpp)
target_link_libraries(bamboo_instanced_aa_tests PRIVATE bamboo bamboo_dawn)
target_include_directories(bamboo_instanced_aa_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME instanced_aa COMMAND bamboo_instanced_aa_tests)

# Canvas2D: state/transforms/paths/gradients/text/images/presets/component.
add_executable(bamboo_canvas_tests tests/canvas_test.cpp)
target_link_libraries(bamboo_canvas_tests PRIVATE bamboo)
add_test(NAME canvas COMMAND bamboo_canvas_tests)

# Colour picker: HSV/hex logic, theme defaults, toggles, presets and drag/click.
add_executable(bamboo_colorpicker_tests tests/colorpicker_test.cpp)
target_link_libraries(bamboo_colorpicker_tests PRIVATE bamboo)
target_include_directories(bamboo_colorpicker_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME colorpicker COMMAND bamboo_colorpicker_tests)

# Slider: logic, range, state/registry, geometry, interactions and styling.
add_executable(bamboo_slider_tests tests/slider_test.cpp)
target_link_libraries(bamboo_slider_tests PRIVATE bamboo PkgConfig::GLFW3)
target_include_directories(bamboo_slider_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME slider COMMAND bamboo_slider_tests)

# Scene3D: math/meshes/OBJ/scene manifests/component/GPU render+instancing.
add_executable(bamboo_scene3d_tests tests/scene3d_test.cpp)
target_link_libraries(bamboo_scene3d_tests PRIVATE bamboo)
add_test(NAME scene3d COMMAND bamboo_scene3d_tests)

# Data-driven post-process effects: manifests, chain plan, Element API, GPU.
add_executable(bamboo_gpu_effects_tests tests/gpu_effects_test.cpp)
target_link_libraries(bamboo_gpu_effects_tests PRIVATE bamboo)
add_test(NAME gpu_effects COMMAND bamboo_gpu_effects_tests)

# Five ported React Bits components: manifests, licensing, state and wiring.
add_executable(bamboo_ported_components_tests tests/ported_components_test.cpp)
target_link_libraries(bamboo_ported_components_tests PRIVATE bamboo)
target_include_directories(bamboo_ported_components_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(bamboo_ported_components_tests PRIVATE
    BAMBOO_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME ported_components COMMAND bamboo_ported_components_tests)

# IME: config/registry, fake backend contract, state machine, text helpers,
# editable node integration, IBus smoke (skips when no bus) and code editor.
add_executable(bamboo_ime_tests tests/ime_test.cpp)
target_link_libraries(bamboo_ime_tests PRIVATE bamboo bamboo_treesitter)
target_include_directories(bamboo_ime_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(bamboo_ime_tests PRIVATE
    BAMBOO_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME ime COMMAND bamboo_ime_tests)

# Linux XDG portal file chooser helper: URI conversion, request path/token
# handling, options variant and Response parsing (no live portal needed).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND BAMBOO_FILEPORTAL_GIO_FOUND)
    add_executable(bamboo_file_portal_tests
        tests/file_portal_test.cpp
        src/platform/linux/file_portal.cpp
        src/platform/linux/gio_dynamic.cpp)
    target_link_libraries(bamboo_file_portal_tests PRIVATE
        PkgConfig::BAMBOO_FILEPORTAL_GIO)
    target_include_directories(bamboo_file_portal_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(bamboo_file_portal_tests PRIVATE BAMBOO_HAVE_GIO=1)
    add_test(NAME file_portal COMMAND bamboo_file_portal_tests)
endif()

# App identity + desktop integration tests (parser, golden artifacts, XDG
# install/remove, containers, backend registry, docs ES/EN parity).
set(BAMBOO_TEST_GENERATED_IDENTITY
    "${CMAKE_CURRENT_BINARY_DIR}/appmeta/bamboo_icon_probe_example/generated/app_identity.generated.cpp")
set_source_files_properties("${BAMBOO_TEST_GENERATED_IDENTITY}" PROPERTIES GENERATED TRUE)
add_executable(bamboo_app_identity_tests
    tests/app_identity_test.cpp
    "${BAMBOO_TEST_GENERATED_IDENTITY}")
target_link_libraries(bamboo_app_identity_tests PRIVATE bamboo)
target_include_directories(bamboo_app_identity_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(bamboo_app_identity_tests PRIVATE
    BAMBOO_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    BAMBOO_ICONPACK_TOOL="$<TARGET_FILE:bamboo_iconpack>"
    BAMBOO_APPMETA_TEST_STAGING="${CMAKE_CURRENT_BINARY_DIR}/appmeta/bamboo_icon_probe_example")
add_dependencies(bamboo_app_identity_tests bamboo_icon_probe_example_app_metadata)
add_test(NAME app_identity COMMAND bamboo_app_identity_tests)

if(APPLE AND TARGET bamboo_text_example)
    # First-frame smoke only; the app exits after presenting one Cocoa/Metal frame.
    add_test(NAME macos_window_smoke COMMAND bamboo_text_example)
    set_tests_properties(macos_window_smoke PROPERTIES
        ENVIRONMENT "BAMBOO_MACOS_WINDOW_SMOKE=1"
        TIMEOUT 30)
endif()

if(APPLE)
    # Contract test: attach must reject a host-owned layer without replacing it;
    # standalone capture must restore the layerless view on shutdown.
    add_executable(bamboo_macos_surface_ownership_test
        tests/macos_surface_ownership_test.mm)
    target_link_libraries(bamboo_macos_surface_ownership_test PRIVATE
        bamboo
        PkgConfig::GLFW3
        ${BAMBOO_COCOA_FRAMEWORK}
        ${BAMBOO_METAL_FRAMEWORK}
        ${BAMBOO_QUARTZCORE_FRAMEWORK})
    target_include_directories(bamboo_macos_surface_ownership_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    add_test(NAME macos_surface_ownership
        COMMAND bamboo_macos_surface_ownership_test)
endif()

add_test(NAME app_metadata_tool
    COMMAND ${CMAKE_COMMAND}
        "-DTOOL=$<TARGET_FILE:bamboo_iconpack>"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/app_metadata_test.cmake")

# Native Surface API: external plugin loading, PIXELS/SHARED_TEXTURE/
# PRIMITIVES/GPU_COMMANDS frames, C GPU command table and the native_surface
# component. The test plugin is a real shared library loaded with dlopen.
add_library(bamboo_native_surface_test_plugin MODULE tests/native_surface_plugin.cpp)
target_include_directories(bamboo_native_surface_test_plugin PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include")
add_library(bamboo_native_surface_bad_plugin MODULE tests/native_surface_bad_plugin.cpp)
target_include_directories(bamboo_native_surface_bad_plugin PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include")

add_executable(bamboo_native_surface_tests tests/native_surface_test.cpp)
target_link_libraries(bamboo_native_surface_tests PRIVATE bamboo bamboo_dawn)
target_include_directories(bamboo_native_surface_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(bamboo_native_surface_tests PRIVATE
    BAMBOO_NATIVE_TEST_PLUGIN="$<TARGET_FILE:bamboo_native_surface_test_plugin>"
    BAMBOO_NATIVE_BAD_PLUGIN="$<TARGET_FILE:bamboo_native_surface_bad_plugin>")
add_dependencies(bamboo_native_surface_tests
    bamboo_native_surface_test_plugin bamboo_native_surface_bad_plugin)
add_test(NAME native_surface COMMAND bamboo_native_surface_tests)

# SharedTexture public API: descriptor validation, feature probe and graceful
# unsupported import behavior (headless GPU parts skip when unavailable).
add_executable(bamboo_shared_texture_tests tests/shared_texture_test.cpp)
target_link_libraries(bamboo_shared_texture_tests PRIVATE bamboo bamboo_dawn)
target_include_directories(bamboo_shared_texture_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME shared_texture COMMAND bamboo_shared_texture_tests)

# ExternalDawnSurface public API: shared Dawn device/queue/encoder rendering,
# depth correctness, compute-to-render ordering, resize, multi-surface,
# fixed-grid animation scheduling, thread safety, and stress tests.
add_executable(bamboo_external_dawn_surface_tests tests/external_dawn_surface_test.cpp)
target_link_libraries(bamboo_external_dawn_surface_tests PRIVATE bamboo bamboo_dawn)
target_include_directories(bamboo_external_dawn_surface_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME external_dawn_surface COMMAND bamboo_external_dawn_surface_tests)

# Minimal ExternalDawnSurface example: depth-tested rotating 3D cube.
add_executable(bamboo_external_dawn_surface_example examples/external_dawn_surface/main.cpp)
target_link_libraries(bamboo_external_dawn_surface_example PRIVATE bamboo bamboo_dawn)

# Native surface example: a small plugin library + window that embeds it.
add_library(bamboo_native_surface_example_plugin MODULE examples/native_surface/plugin.cpp)
target_include_directories(bamboo_native_surface_example_plugin PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include")
add_executable(bamboo_native_surface_example examples/native_surface/main.cpp)
target_link_libraries(bamboo_native_surface_example PRIVATE bamboo)
target_compile_definitions(bamboo_native_surface_example PRIVATE
    BAMBOO_NATIVE_EXAMPLE_PLUGIN="$<TARGET_FILE:bamboo_native_surface_example_plugin>")
add_dependencies(bamboo_native_surface_example bamboo_native_surface_example_plugin)

bamboo_app_metadata_finalize_install_user()

endif() # BAMBOO_BUILD_DEVELOPER_TARGETS

# ── Windows GUI subsystem for windowed apps ────────────────────────────────
# Without this, launching any example from Explorer/double-click opens an
# extra console window next to the BamboUI window. Tests and CLI tools stay
# console-subsystem so ctest and redirection keep working.
if(BAMBOO_NATIVE_WINDOWS)
    foreach(_bamboo_gui_target IN ITEMS
        bamboo_text_example
        bamboo_discord_example
        bamboo_border_resize_example
        bamboo_random_bench_example
        bamboo_deep_tree_bench_example
        bamboo_bench_scene
        bamboo_dynamic_texture_example
        bamboo_snake_example
        bamboo_font_test_example
        bamboo_effects_lab_example
        bamboo_anim_gallery_example
        bamboo_gpu_showcase_example
        bamboo_external_dawn_surface_example
        bamboo_icon_probe_example
        bamboo_devtools
        bamboo_wise_port
        bamboo_layout_system_example)
        if(TARGET ${_bamboo_gui_target})
            set_target_properties(${_bamboo_gui_target} PROPERTIES WIN32_EXECUTABLE ON)
            if(MSVC)
                # Examples define int main(); point the Windows-subsystem link
                # at the CRT's main() entry instead of WinMain.
                target_link_options(${_bamboo_gui_target} PRIVATE "/ENTRY:mainCRTStartup")
            endif()
        endif()
    endforeach()
endif()

# ── Install ─────────────────────────────────────────────────────────────────
# `cmake --install build --prefix <dir>` produces one folder with exactly what
# an application needs: the headers and libbamboo.so. Copy that folder
# anywhere and compile with -I<dir>/include -L<dir>/lib -lbamboo.
include(GNUInstallDirs)
# RUNTIME/ARCHIVE cover the native Windows port (bamboo.dll in bin/,
# bamboo.lib import library in lib/); LIBRARY covers libbamboo.so on Linux.
install(TARGETS bamboo
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT bamboo-sdk
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT bamboo-sdk
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT bamboo-sdk)
install(DIRECTORY include/bamboo DESTINATION ${CMAKE_INSTALL_INCLUDEDIR} COMPONENT bamboo-sdk)
configure_file(cmake/bamboo.pc.in "${CMAKE_CURRENT_BINARY_DIR}/bamboo.pc" @ONLY)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/bamboo.pc"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig COMPONENT bamboo-sdk)

# NOTE (windows-port): the MinGW libstdc++/libgcc_eh archives that
# older cross attempts linked here are intentionally NOT linked any
# more. ICU is now built natively for the MSVC ABI (see
# cmake/Dependencies.cmake), so nothing references GCC symbols; the
# weak shims in sse_intrinsics_shim.c only cover SSE intrinsics that
# GCC-built objects used to pull in. Re-adding MinGW archives mixes
# two C runtimes and breaks the link (EH/UCRT mismatches).

message(STATUS "BamboUI ${PROJECT_VERSION} configured")
