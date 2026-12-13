cmake_minimum_required(VERSION 3.25)
project(l-ui VERSION 0.1.0 LANGUAGES CXX)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/LayerliveAssets.cmake")

if(NOT TARGET SDL3::SDL3)
    find_package(SDL3 3.2 CONFIG REQUIRED)
endif()
if(NOT TARGET SDL3_ttf::SDL3_ttf)
    find_package(SDL3_ttf 3.4 CONFIG REQUIRED)
endif()
if(NOT TARGET SDL3_image::SDL3_image)
    find_package(SDL3_image 3.2 CONFIG REQUIRED)
endif()

add_library(layerlive_ui STATIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ui.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/bitmap.cpp"
)
add_library(layerlive::ui ALIAS layerlive_ui)
add_library(l-ui::ui ALIAS layerlive_ui)
target_compile_features(layerlive_ui PUBLIC cxx_std_17)
target_include_directories(layerlive_ui PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(layerlive_ui
    PUBLIC SDL3::SDL3
    PRIVATE SDL3_ttf::SDL3_ttf SDL3_image::SDL3_image
)

if(WIN32)
    target_compile_definitions(layerlive_ui PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX SDL_MAIN_HANDLED)
    target_link_libraries(layerlive_ui PRIVATE user32 comctl32)
endif()

if(MSVC)
    target_compile_options(layerlive_ui PRIVATE /W4 /permissive-)
else()
    target_compile_options(layerlive_ui PRIVATE -Wall -Wextra)
endif()
