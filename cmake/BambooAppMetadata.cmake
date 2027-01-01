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

# App identity metadata: manifest validation, artifact generation, embedded
# runtime identity, install rules and per-user XDG installation helpers.
#
# Usage:
#   include(cmake/BambooAppMetadata.cmake)
#   bamboo_app_metadata(<target>
#       MANIFEST <path/to/app.bamboo.json>
#       [EMBED_RUNTIME_IDENTITY]
#       [STAGING_DIR <dir>]
#       [EXEC <executable-name-or-path>])
#   bamboo_app_metadata_finalize_install_user()
#
# The target links `bamboo` (the library provides decoding helpers). The tool
# target `bamboo_iconpack` is created automatically if not already defined.

set(_BAMBOO_DESKTOP_MODULE_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")

if(NOT TARGET bamboo_desktop_core)
    add_library(bamboo_desktop_core OBJECT
        "${_BAMBOO_DESKTOP_MODULE_ROOT}/src/platform/desktop/app_identity.cpp"
        "${_BAMBOO_DESKTOP_MODULE_ROOT}/src/platform/desktop/manifest.cpp"
        "${_BAMBOO_DESKTOP_MODULE_ROOT}/src/platform/desktop/desktop_entry.cpp"
        "${_BAMBOO_DESKTOP_MODULE_ROOT}/src/platform/desktop/icon_image.cpp"
        "${_BAMBOO_DESKTOP_MODULE_ROOT}/src/platform/desktop/icon_image_write_impl.cpp"
        "${_BAMBOO_DESKTOP_MODULE_ROOT}/src/platform/desktop/icon_theme.cpp")
    target_include_directories(bamboo_desktop_core
        PUBLIC "${_BAMBOO_DESKTOP_MODULE_ROOT}/include"
        PRIVATE "${_BAMBOO_DESKTOP_MODULE_ROOT}/third_party/stb")
    set_target_properties(bamboo_desktop_core PROPERTIES
        CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF
        POSITION_INDEPENDENT_CODE ON)
    if(NOT MSVC)
        target_compile_options(bamboo_desktop_core PRIVATE -Wall -Wextra -Wno-unused-parameter)
    endif()
endif()

if(NOT TARGET bamboo_iconpack)
    add_executable(bamboo_iconpack
        "${_BAMBOO_DESKTOP_MODULE_ROOT}/tools/bamboo_iconpack.cpp"
        "${_BAMBOO_DESKTOP_MODULE_ROOT}/tools/iconpack_stb_image_impl.cpp")
    target_link_libraries(bamboo_iconpack PRIVATE bamboo_desktop_core)
    target_include_directories(bamboo_iconpack PRIVATE
        "${_BAMBOO_DESKTOP_MODULE_ROOT}/include"
        "${_BAMBOO_DESKTOP_MODULE_ROOT}/third_party/stb")
    set_target_properties(bamboo_iconpack PROPERTIES
        CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    if(NOT MSVC)
        target_compile_options(bamboo_iconpack PRIVATE -Wall -Wextra -Wno-unused-parameter)
    endif()
endif()

function(_bamboo_app_validate_manifest target manifest)
    if(NOT EXISTS "${manifest}")
        message(FATAL_ERROR
            "bamboo_app_metadata(${target}): manifest not found: ${manifest}")
    endif()
    file(READ "${manifest}" raw)
    string(JSON id ERROR_VARIABLE err GET "${raw}" "id")
    if(err OR id STREQUAL "")
        message(FATAL_ERROR
            "bamboo_app_metadata(${target}): ${manifest}: missing or invalid \"id\": ${err}")
    endif()
    if(id MATCHES "\\.desktop$")
        message(FATAL_ERROR
            "bamboo_app_metadata(${target}): ${manifest}: \"id\" (${id}) must not include .desktop")
    endif()
    if(NOT id MATCHES "^[A-Za-z_][A-Za-z0-9_-]*(\\.[A-Za-z_][A-Za-z0-9_-]*)+$")
        message(FATAL_ERROR
            "bamboo_app_metadata(${target}): ${manifest}: \"id\" (${id}) must be reverse-DNS ([A-Za-z_][A-Za-z0-9_-]* segments separated by dots)")
    endif()
    foreach(field name comment)
        string(JSON value ERROR_VARIABLE ferr GET "${raw}" "${field}")
        if(ferr OR value STREQUAL "")
            message(FATAL_ERROR
                "bamboo_app_metadata(${target}): ${manifest}: missing or invalid \"${field}\": ${ferr}")
        endif()
    endforeach()
    string(JSON icon ERROR_VARIABLE ierr GET "${raw}" "icon")
    if(ierr OR icon STREQUAL "")
        message(FATAL_ERROR
            "bamboo_app_metadata(${target}): ${manifest}: missing \"icon\" object: ${ierr}")
    endif()
    string(JSON master ERROR_VARIABLE merr GET "${icon}" "master")
    if(merr OR master STREQUAL "")
        message(FATAL_ERROR
            "bamboo_app_metadata(${target}): ${manifest}: missing \"icon.master\": ${merr}")
    endif()
    get_filename_component(manifest_dir "${manifest}" DIRECTORY)
    if(NOT EXISTS "${manifest_dir}/${master}")
        message(FATAL_ERROR
            "bamboo_app_metadata(${target}): ${manifest}: icon.master file not found: ${manifest_dir}/${master}")
    endif()
    foreach(field svg symbolic)
        string(JSON rel ERROR_VARIABLE serr GET "${icon}" "${field}")
        if(NOT serr AND NOT rel STREQUAL "")
            if(NOT EXISTS "${manifest_dir}/${rel}")
                message(FATAL_ERROR
                    "bamboo_app_metadata(${target}): ${manifest}: icon.${field} file not found: ${manifest_dir}/${rel}")
            endif()
        endif()
    endforeach()
endfunction()

function(_bamboo_app_manifest_deps manifest out_deps)
    set(deps "${manifest}")
    file(READ "${manifest}" raw)
    get_filename_component(manifest_dir "${manifest}" DIRECTORY)
    string(JSON icon ERROR_VARIABLE ierr GET "${raw}" "icon")
    if(NOT ierr AND NOT icon STREQUAL "")
        foreach(field master svg symbolic)
            string(JSON rel ERROR_VARIABLE serr GET "${icon}" "${field}")
            if(NOT serr AND NOT rel STREQUAL "")
                list(APPEND deps "${manifest_dir}/${rel}")
            endif()
        endforeach()
    endif()
    set(${out_deps} "${deps}" PARENT_SCOPE)
endfunction()

function(bamboo_app_metadata target)
    cmake_parse_arguments(ARG "EMBED_RUNTIME_IDENTITY" "MANIFEST;STAGING_DIR;EXEC" "" ${ARGN})
    if(ARG_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR
            "bamboo_app_metadata(${target}): unexpected arguments: ${ARG_UNPARSED_ARGUMENTS}")
    endif()
    if(NOT ARG_MANIFEST)
        set(default_manifest "${CMAKE_CURRENT_SOURCE_DIR}/assets/app.bamboo.json")
        if(EXISTS "${default_manifest}")
            set(ARG_MANIFEST "${default_manifest}")
        else()
            message(FATAL_ERROR
                "bamboo_app_metadata(${target}): MANIFEST is required (no ${default_manifest})")
        endif()
    endif()
    get_filename_component(manifest "${ARG_MANIFEST}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    _bamboo_app_validate_manifest("${target}" "${manifest}")

    if(ARG_STAGING_DIR)
        get_filename_component(staging "${ARG_STAGING_DIR}" ABSOLUTE BASE_DIR "${CMAKE_BINARY_DIR}")
    else()
        set(staging "${CMAKE_CURRENT_BINARY_DIR}/appmeta/${target}")
    endif()
    set(gen_dir "${staging}/generated")
    set(gen_cpp "${gen_dir}/app_identity.generated.cpp")
    set(gen_hpp "${gen_dir}/app_identity.generated.hpp")

    set(exec_args "")
    if(ARG_EXEC)
        set(exec_args --exec "${ARG_EXEC}")
    endif()

    _bamboo_app_manifest_deps("${manifest}" deps)

    add_custom_command(
        OUTPUT "${staging}/.stamp" "${gen_cpp}" "${gen_hpp}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${staging}"
        COMMAND "$<TARGET_FILE:bamboo_iconpack>" generate
                --manifest "${manifest}"
                --staging "${staging}"
                --generated-cpp "${gen_cpp}"
                --generated-header "${gen_hpp}"
                ${exec_args}
        COMMAND "${CMAKE_COMMAND}" -E touch "${staging}/.stamp"
        DEPENDS bamboo_iconpack ${deps}
        COMMENT "Generating BamboUI app metadata for ${target}"
        VERBATIM)
    add_custom_target(${target}_app_metadata
        DEPENDS "${staging}/.stamp" "${gen_cpp}" "${gen_hpp}")

    if(ARG_EMBED_RUNTIME_IDENTITY)
        set_source_files_properties("${gen_cpp}" PROPERTIES GENERATED TRUE)
        target_sources(${target} PRIVATE "${gen_cpp}")
        target_include_directories(${target} PRIVATE "${gen_dir}")
    endif()
    add_dependencies(${target} ${target}_app_metadata)

    set_target_properties(${target} PROPERTIES
        BAMBOO_APPMETA_STAGING "${staging}"
        BAMBOO_APPMETA_MANIFEST "${manifest}"
        BAMBOO_APPMETA_EXEC "${ARG_EXEC}")

    include(GNUInstallDirs)
    install(DIRECTORY "${staging}/share/" DESTINATION "${CMAKE_INSTALL_DATADIR}")

    set(per_target_exec_args "")
    if(ARG_EXEC)
        set(per_target_exec_args --exec "${ARG_EXEC}")
    endif()
    add_custom_target(${target}_install_user
        COMMAND "$<TARGET_FILE:bamboo_iconpack>" install-user
                --manifest "${manifest}" ${per_target_exec_args}
        DEPENDS bamboo_iconpack "${manifest}"
        COMMENT "Installing per-user desktop integration for ${target}"
        VERBATIM)

    set_property(GLOBAL APPEND PROPERTY BAMBOO_APP_INSTALL_USER_ENTRIES_STR
        "${manifest}|${ARG_EXEC}@@")
endfunction()

function(bamboo_app_metadata_finalize_install_user)
    get_property(entries GLOBAL PROPERTY BAMBOO_APP_INSTALL_USER_ENTRIES_STR)
    string(REPLACE ";" "" entries_joined "${entries}")
    if(NOT TARGET install-user)
        add_custom_target(install-user
            COMMAND "${CMAKE_COMMAND}"
                    "-DTOOL=$<TARGET_FILE:bamboo_iconpack>"
                    "-DENTRIES=${entries_joined}"
                    -P "${_BAMBOO_DESKTOP_MODULE_ROOT}/cmake/BambooInstallUser.cmake"
            DEPENDS bamboo_iconpack
            COMMENT "Installing per-user desktop integration"
            VERBATIM)
    endif()
endfunction()

# AppImage AppDir layout helper. Stages .desktop, root icon, .DirIcon, AppRun
# and usr/share/{applications,icons/hicolor,metainfo} reusing the artifacts
# generated by bamboo_app_metadata.
function(bamboo_app_appdir target)
    cmake_parse_arguments(ARG "" "OUTPUT_DIR;EXEC" "" ${ARGN})
    get_target_property(staging "${target}" BAMBOO_APPMETA_STAGING)
    get_target_property(manifest "${target}" BAMBOO_APPMETA_MANIFEST)
    if(NOT staging OR staging MATCHES "-NOTFOUND$")
        message(FATAL_ERROR
            "bamboo_app_appdir(${target}): call bamboo_app_metadata(${target} ...) first")
    endif()
    if(ARG_OUTPUT_DIR)
        get_filename_component(outdir "${ARG_OUTPUT_DIR}" ABSOLUTE BASE_DIR "${CMAKE_BINARY_DIR}")
    else()
        set(outdir "${CMAKE_CURRENT_BINARY_DIR}/appdir/${target}")
    endif()
    if(NOT ARG_EXEC)
        set(ARG_EXEC "$<TARGET_FILE:${target}>")
    endif()
    add_custom_target(${target}_appdir
        COMMAND "${CMAKE_COMMAND}"
                "-DSTAGING=${staging}"
                "-DOUTPUT_DIR=${outdir}"
                "-DEXECUTABLE=${ARG_EXEC}"
                "-DMANIFEST=${manifest}"
                -P "${_BAMBOO_DESKTOP_MODULE_ROOT}/cmake/BambooAppDir.cmake"
        DEPENDS ${target}_app_metadata
        COMMENT "Staging AppImage AppDir for ${target}"
        VERBATIM)
endfunction()
