include_guard(GLOBAL)

function(layerlive_embed_assets target)
    cmake_parse_arguments(PARSE_ARGV 1 EMBED "" "NAME;BASE_DIR" "FILES")
    if(NOT TARGET "${target}")
        message(FATAL_ERROR "layerlive_embed_assets requires an existing target: ${target}")
    endif()
    if(EMBED_UNPARSED_ARGUMENTS OR EMBED_KEYWORDS_MISSING_VALUES
       OR NOT EMBED_NAME MATCHES "^[A-Za-z][A-Za-z0-9_]*$" OR NOT EMBED_BASE_DIR OR NOT EMBED_FILES)
        message(FATAL_ERROR "Usage: layerlive_embed_assets(target NAME identifier BASE_DIR directory FILES relative_files...)")
    endif()

    cmake_path(ABSOLUTE_PATH EMBED_BASE_DIR NORMALIZE OUTPUT_VARIABLE base)
    set(output_dir "${CMAKE_CURRENT_BINARY_DIR}/layerlive_assets/${target}/${EMBED_NAME}")
    set(include_dir "${output_dir}/include")
    set(generator "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/EmbedAsset.cmake")

    set(names "")
    set(declarations "")
    set(entries "")
    set(sources "")
    foreach(file IN LISTS EMBED_FILES)
        cmake_path(SET name NORMALIZE "${file}")
        cmake_path(IS_RELATIVE name is_relative)
        if(NOT is_relative OR name MATCHES "^\\.\\.(/|$)" OR name IN_LIST names)
            message(FATAL_ERROR "Asset paths must be unique and relative to BASE_DIR: ${file}")
        endif()
        set(input "${base}/${name}")
        if(NOT EXISTS "${input}" OR IS_DIRECTORY "${input}")
            message(FATAL_ERROR "Embedded asset must be a file: ${input}")
        endif()

        list(APPEND names "${name}")
        string(SHA256 key "${input}")
        set(symbol "asset_${key}")
        set(source "${output_dir}/${symbol}.cpp")
        add_custom_command(
            OUTPUT "${source}"
            COMMAND "${CMAKE_COMMAND}" "-DINPUT=${input}" "-DOUTPUT=${source}"
                "-DBUNDLE=${EMBED_NAME}" "-DSYMBOL=${symbol}" -P "${generator}"
            DEPENDS "${input}" "${generator}"
            COMMENT "Embedding ${name}"
            VERBATIM
        )
        list(APPEND sources "${source}")
        string(HEX "${name}" name_hex)
        string(REGEX REPLACE "(..)" "\\\\x\\1" name_literal "${name_hex}")
        string(APPEND declarations "extern const AssetView ${symbol};\n")
        string(APPEND entries "        {\"${name_literal}\", embedded::${EMBED_NAME}::${symbol}},\n")
    endforeach()

    file(CONFIGURE OUTPUT "${include_dir}/layerlive_assets/${EMBED_NAME}.hpp" CONTENT [=[
#pragma once
#include <layerlive/assets.hpp>

namespace layerlive::ui::assets {
AssetBundle @EMBED_NAME@() noexcept;
}
]=] @ONLY)
    set(registry "${output_dir}/bundle.cpp")
    file(CONFIGURE OUTPUT "${registry}" CONTENT [=[
#include <layerlive_assets/@EMBED_NAME@.hpp>

namespace layerlive::ui::embedded::@EMBED_NAME@ {
@declarations@}

namespace layerlive::ui::assets {
AssetBundle @EMBED_NAME@() noexcept
{
    static const AssetEntry entries[] = {
@entries@    };
    return {entries, sizeof(entries) / sizeof(entries[0])};
}
}
]=] @ONLY)

    target_sources("${target}" PRIVATE "${registry}" ${sources})
    target_include_directories("${target}" PUBLIC "$<BUILD_INTERFACE:${include_dir}>")
endfunction()
