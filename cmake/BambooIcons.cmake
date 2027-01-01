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

# Icon package imports.
#
# For every installed package with SVG files (or JS icon modules that embed a
# `data:image/svg+xml;base64,...` preview) this creates a header at:
#
#   <generated>/node_modules/<package>
#
# so application code can write:
#
#   #include <node_modules/@proicons/react>
#   using namespace bamboo::icons::proicons;
#   ...
#   icon::set(home)
#
# The header exposes `inline constexpr bamboo::icon::Icon <name>{"pack:name"};`
# constants. The runtime IconPack resolves the same aliases from the package.

function(bamboo_icon_prefix package out)
    if(package MATCHES "^@([^/]+)/(.+)$")
        set(scope "${CMAKE_MATCH_1}")
        set(name "${CMAKE_MATCH_2}")
    elseif(package MATCHES "^@(.+)$")
        set(scope "")
        set(name "${CMAKE_MATCH_1}")
    else()
        set(scope "")
        set(name "${package}")
    endif()

    foreach(suffix "-icons-react" "-icons-solid" "-icons" "-react" "-static" "-svg")
        string(REGEX REPLACE "${suffix}$" "" name "${name}")
    endforeach()

    if(name STREQUAL "icon" OR name STREQUAL "icons" OR name STREQUAL "react" OR
       name STREQUAL "vue" OR name STREQUAL "svelte" OR name STREQUAL "")
        if(NOT scope STREQUAL "")
            set(name "${scope}")
        endif()
    endif()
    if(name STREQUAL "")
        set(name "icons")
    endif()
    string(TOLOWER "${name}" name)
    set(${out} "${name}" PARENT_SCOPE)
endfunction()

function(bamboo_icon_name input out)
    string(TOLOWER "${input}" value)
    string(REGEX REPLACE "[^a-z0-9]+" "-" value "${value}")
    string(REGEX REPLACE "^-+" "" value "${value}")
    string(REGEX REPLACE "-+$" "" value "${value}")
    if(value STREQUAL "")
        set(value "icon")
    endif()
    set(${out} "${value}" PARENT_SCOPE)
endfunction()

function(bamboo_generate_icon_imports root out_dir)
    get_filename_component(_bamboo_source_dir "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/.." ABSOLUTE)

    # Regenerate from scratch so renamed/removed packages do not leave stale
    # headers behind in the build tree.
    file(REMOVE_RECURSE "${out_dir}/node_modules")
    if(NOT IS_DIRECTORY "${root}")
        return()
    endif()

    file(MAKE_DIRECTORY "${out_dir}/node_modules")

    # Direct packages and scoped packages (@scope/package).
    set(packages "")
    file(GLOB top RELATIVE "${root}" "${root}/*")
    foreach(entry IN LISTS top)
        if(NOT IS_DIRECTORY "${root}/${entry}")
            continue()
        endif()
        if(entry MATCHES "^@")
            # @proicons is itself a package when it contains icon files.
            file(GLOB direct_icons "${root}/${entry}/*.svg" "${root}/${entry}/*.js")
            if(direct_icons)
                list(APPEND packages "${entry}")
            endif()
            file(GLOB children RELATIVE "${root}/${entry}" "${root}/${entry}/*")
            foreach(child IN LISTS children)
                if(IS_DIRECTORY "${root}/${entry}/${child}")
                    list(APPEND packages "${entry}/${child}")
                endif()
            endforeach()
        else()
            list(APPEND packages "${entry}")
        endif()
    endforeach()

    foreach(package IN LISTS packages)
        set(package_dir "${root}/${package}")
        file(GLOB_RECURSE svgs CONFIGURE_DEPENDS "${package_dir}/*.svg")
        file(GLOB_RECURSE scripts CONFIGURE_DEPENDS "${package_dir}/*.js")

        set(records "")
        foreach(svg IN LISTS svgs)
            get_filename_component(stem "${svg}" NAME_WE)
            bamboo_icon_name("${stem}" icon_name)
            file(RELATIVE_PATH rel "${package_dir}" "${svg}")
            string(REPLACE "\\" "/" rel "${rel}")
            string(REGEX REPLACE "\\.svg$" "" rel "${rel}")
            string(REPLACE "/" ":" rel_alias "${rel}")
            list(APPEND records "${icon_name}|${rel_alias}|${svg}")
        endforeach()

        foreach(js IN LISTS scripts)
            file(READ "${js}" js_text)
            string(FIND "${js_text}" "data:image/svg+xml;base64," preview_at)
            if(preview_at EQUAL -1)
                continue()
            endif()

            set(icon_name "")
            if(js_text MATCHES "name: \"([^\"]+)\"")
                set(icon_name "${CMAKE_MATCH_1}")
            else()
                get_filename_component(icon_name "${js}" NAME_WE)
                string(REGEX REPLACE "Icon$" "" icon_name "${icon_name}")
            endif()
            bamboo_icon_name("${icon_name}" icon_name)

            file(RELATIVE_PATH rel "${package_dir}" "${js}")
            string(REPLACE "\\" "/" rel "${rel}")
            string(REGEX REPLACE "\\.js$" "" rel "${rel}")
            string(REPLACE "/" ":" rel_alias "${rel}")
            list(APPEND records "${icon_name}|${rel_alias}|${js}")
        endforeach()


        if(NOT records)
            continue()
        endif()

        bamboo_icon_prefix("${package}" prefix)
        string(MAKE_C_IDENTIFIER "${prefix}" namespace_name)

        set(cpp_keywords alignas alignof and and_eq asm auto bitand bitor bool break case catch char
            char8_t char16_t char32_t class compl concept const consteval constexpr constinit
            const_cast continue co_await co_return co_yield decltype default delete do double
            dynamic_cast else enum explicit export extern false float for friend goto if inline
            int long mutable namespace new noexcept not not_eq nullptr operator or or_eq private
            protected public register reinterpret_cast requires return short signed sizeof static
            static_assert static_cast struct switch template this thread_local throw true try
            typedef typeid typename union unsigned using virtual void volatile wchar_t while xor
            xor_eq)
        set(used "")
        set(used_idents "")
        set(body "")
        foreach(record IN LISTS records)
            string(REPLACE "|" ";" parts "${record}")
            list(GET parts 0 icon_name)
            list(GET parts 1 rel_alias)
            list(GET parts 2 icon_source)

            set(alias "${prefix}:${icon_name}")
            if(alias IN_LIST used)
                set(alias "${prefix}:${rel_alias}")
            endif()
            if(alias IN_LIST used)
                continue()
            endif()
            list(APPEND used "${alias}")

            string(TOLOWER "${icon_name}" ident_source)
            string(MAKE_C_IDENTIFIER "${ident_source}" ident)
            if(ident MATCHES "^[0-9]")
                set(ident "_${ident}")
            endif()
            if(ident IN_LIST cpp_keywords)
                set(ident "${ident}_")
            endif()
            if(ident IN_LIST used_idents)
                string(MAKE_C_IDENTIFIER "${rel_alias}" ident)
            endif()
            list(APPEND used_idents "${ident}")

            string(REPLACE "\"" "\\\"" alias_escaped "${alias}")
            # Generated handles point at their own asset. The runtime uses it to
            # read one file instead of scanning every package in node_modules.
            file(RELATIVE_PATH icon_source_rel "${_bamboo_source_dir}" "${icon_source}")
            if(icon_source_rel MATCHES "^\\.\\.")
                set(icon_source_rel "${icon_source}")
            endif()
            string(REPLACE "\\" "/" icon_source_rel "${icon_source_rel}")
            string(REPLACE "\"" "\\\"" icon_source_escaped "${icon_source_rel}")
            string(APPEND body
                "inline constexpr ::bamboo::icon::Icon ${ident}{\"${alias_escaped}\", \"${icon_source_escaped}\"};\n")
        endforeach()

        if(body STREQUAL "")
            continue()
        endif()

        get_filename_component(package_parent "${package}" DIRECTORY)
        if(NOT package_parent STREQUAL "")
            file(MAKE_DIRECTORY "${out_dir}/node_modules/${package_parent}")
        endif()

        string(CONCAT header
"// Generated by cmake/BambooIcons.cmake. Do not edit.\n"
"#pragma once\n"
"#include <bamboo/components/icon/IconApi.hpp>\n"
"\n"
"namespace bamboo::icons::${namespace_name} {\n"
"\n"
"${body}"
"\n"
"} // namespace bamboo::icons::${namespace_name}\n")
        file(WRITE "${out_dir}/node_modules/${package}" "${header}")
        message(STATUS "Icons: generated import for ${package} (${namespace_name})")
    endforeach()
endfunction()
