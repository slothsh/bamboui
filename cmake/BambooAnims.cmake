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

# Animations are data: every clip is validated here and embedded in the
# library, so a clip ships with the binary and no app has to copy JSON around.
#
#   animations/<scope>/<name>.json
#
# One folder per scope: `global/` holds the clips anyone may use, and every
# other folder is named after the component that owns its clips.
#
# Editing or adding a clip regenerates the table; a duplicate id or a missing
# "id"/"schema" fails the configure with the offending path.
function(bamboo_scan_anims out_table)
    get_filename_component(_bamboo_source_dir "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/.." ABSOLUTE)

    file(GLOB clips CONFIGURE_DEPENDS
        "${_bamboo_source_dir}/animations/*/*.json"
        "${_bamboo_source_dir}/animations/*/*/*.json")

    set(entries "")
    set(seen "")
    set(index 0)

    foreach(clip IN LISTS clips)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${clip}")
        file(READ "${clip}" raw)

        string(JSON id ERROR_VARIABLE id_error GET "${raw}" id)
        if(id_error OR NOT id)
            message(FATAL_ERROR "anim '${clip}': {\"id\"} is required: ${id_error}")
        endif()

        string(JSON schema ERROR_VARIABLE schema_error GET "${raw}" schema)
        if(schema_error)
            message(FATAL_ERROR "anim '${clip}': {\"schema\"} is required")
        endif()
        if(NOT schema STREQUAL "1" AND NOT schema STREQUAL "2")
            message(FATAL_ERROR "anim '${clip}': unsupported {\"schema\"} '${schema}' (expected 1 or 2)")
        endif()

        string(JSON scope ERROR_VARIABLE scope_error GET "${raw}" scope)
        if(scope_error OR NOT scope)
            message(FATAL_ERROR "anim '${clip}': {\"scope\"} is required")
        endif()
        string(FIND "${id}" "${scope}/" scope_prefix_pos)
        if(NOT scope_prefix_pos EQUAL 0)
            message(FATAL_ERROR "anim '${clip}': id '${id}' must start with scope '${scope}/'")
        endif()

        string(JSON trigger ERROR_VARIABLE trigger_error GET "${raw}" trigger)
        if(NOT trigger_error AND NOT trigger STREQUAL "")
            set(allowed_triggers hover press click toggle loop enter exit state manual)
            list(FIND allowed_triggers "${trigger}" trigger_ok)
            if(trigger_ok EQUAL -1)
                message(FATAL_ERROR "anim '${clip}': unknown trigger '${trigger}'")
            endif()
        endif()

        string(JSON description ERROR_VARIABLE description_error GET "${raw}" description)
        if(description_error OR description STREQUAL "")
            message(FATAL_ERROR "anim '${clip}': {\"description\"} is required")
        endif()

        if(schema STREQUAL "2")
            string(JSON keyframes_type ERROR_VARIABLE keyframes_error TYPE "${raw}" keyframes)
            if(keyframes_error OR NOT keyframes_type STREQUAL "OBJECT")
                message(FATAL_ERROR "anim '${clip}': schema 2 needs a {\"keyframes\"} object: ${keyframes_error}")
            endif()
            string(JSON keyframes_len ERROR_VARIABLE keyframes_len_error LENGTH "${raw}" keyframes)
            if(keyframes_len_error OR keyframes_len LESS 1)
                message(FATAL_ERROR "anim '${clip}': {\"keyframes\"} cannot be empty")
            endif()
            string(JSON animation_type ERROR_VARIABLE animation_error TYPE "${raw}" animation)
            if(animation_error OR (NOT animation_type STREQUAL "OBJECT" AND NOT animation_type STREQUAL "STRING"))
                message(FATAL_ERROR "anim '${clip}': schema 2 needs {\"animation\"} as an object or shorthand string: ${animation_error}")
            endif()
            if(animation_type STREQUAL "OBJECT")
                string(JSON keywords_type ERROR_VARIABLE keywords_error TYPE "${raw}" animation interpolate_size)
                if(NOT keywords_error AND NOT keywords_type STREQUAL "BOOLEAN")
                    message(FATAL_ERROR "anim '${clip}': animation.interpolate_size must be a boolean")
                endif()
                string(JSON timeline_type ERROR_VARIABLE timeline_error TYPE "${raw}" animation timeline)
                if(NOT timeline_error AND NOT timeline_type STREQUAL "STRING" AND NOT timeline_type STREQUAL "OBJECT")
                    message(FATAL_ERROR "anim '${clip}': animation.timeline must be a string or object")
                endif()
                string(JSON range_type ERROR_VARIABLE range_error TYPE "${raw}" animation range)
                if(NOT range_error AND NOT range_type STREQUAL "STRING")
                    message(FATAL_ERROR "anim '${clip}': animation.range must be a string")
                endif()
            endif()
        else()
            string(JSON keys ERROR_VARIABLE keys_error GET "${raw}" keys)
            string(JSON channels ERROR_VARIABLE channels_error GET "${raw}" channels)
            if(keys_error AND channels_error)
                message(FATAL_ERROR "anim '${clip}': needs \"keys\" or \"channels\"")
            endif()
        endif()

        list(FIND seen "${id}" duplicate)
        if(NOT duplicate EQUAL -1)
            message(FATAL_ERROR "anim '${clip}': id '${id}' is already defined")
        endif()
        list(APPEND seen "${id}")

        file(RELATIVE_PATH relative "${_bamboo_source_dir}" "${clip}")
        set(delimiter "BAMBOO_ANIM_${index}")
        string(APPEND entries
            "    {\"${relative}\", R\"${delimiter}(${raw})${delimiter}\"},\n")
        math(EXPR index "${index} + 1")
    endforeach()

    set(table "${BAMBOO_GENERATED_DIR}/anim_table.cpp")
    set(content "// Generated by cmake/BambooAnims.cmake. Do not edit.\n")
    string(APPEND content "#include \"anim/library.hpp\"\n\n")
    string(APPEND content "namespace bamboo::anim {\n\n")
    string(APPEND content "namespace {\nconstexpr SourceJson kClips[] = {\n")
    string(APPEND content "${entries}")
    string(APPEND content "};\n} // namespace\n\n")
    string(APPEND content "std::span<const SourceJson> embedded_clips() {\n")
    string(APPEND content "    return std::span<const SourceJson>(kClips, sizeof(kClips) / sizeof(kClips[0]));\n")
    string(APPEND content "}\n\n} // namespace bamboo::anim\n")
    file(WRITE "${table}" "${content}")

    set(${out_table} "${table}" PARENT_SCOPE)
endfunction()
