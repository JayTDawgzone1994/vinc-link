cmake_minimum_required(VERSION 3.20)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(vinc_link_generation LANGUAGES CXX)
    include(CTest)
    option(VINC_LINK_INSTALLED_SDK "Use an installed Open-VINC SDK" OFF)
    if(VINC_LINK_INSTALLED_SDK)
        find_package(vinc CONFIG REQUIRED)
    endif()
endif()

set(VINC_LINK_OPEN_VINC_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/../../open-vinc" CACHE PATH "Open-VINC checkout")
set(VINC_LINK_RIBOSOME "" CACHE FILEPATH "Prebuilt host Ribosome executable")
if(TARGET vinc::ribosome)
    set(default_messages "${vinc_DATA_DIR}/messages")
else()
    set(default_messages "${VINC_LINK_OPEN_VINC_SOURCE}/vinc_messages/messages")
endif()
set(VINC_LINK_BUILTINS "${default_messages}" CACHE PATH "Original UserExample*.msg definitions")

function(link_build_host_generator)
    set(BUILD_TESTING OFF)
    set(VINC_INSTALL_SDK OFF)
    add_subdirectory("${VINC_LINK_OPEN_VINC_SOURCE}/src/vinc/ribosome" host-compiler EXCLUDE_FROM_ALL)
endfunction()

if(VINC_LINK_RIBOSOME)
    add_executable(link_host_ribosome IMPORTED)
    set_property(TARGET link_host_ribosome PROPERTY IMPORTED_LOCATION "${VINC_LINK_RIBOSOME}")
    set(generator link_host_ribosome)
elseif(TARGET vinc::ribosome)
    set(generator vinc::ribosome)
elseif(CMAKE_CROSSCOMPILING)
    message(FATAL_ERROR "Provide a native VINC_LINK_RIBOSOME for cross-compilation")
else()
    if(NOT TARGET ribosome)
        link_build_host_generator()
    endif()
    set(generator ribosome)
endif()

set(include_root "${CMAKE_CURRENT_BINARY_DIR}/generated/$<CONFIG>")
set(codec_output "${include_root}/vinc_link_wire")
set(limits "${CMAKE_CURRENT_SOURCE_DIR}/fixtures.limits")
# A deleted input must invalidate old headers even when the command line
# stays identical. Regenerate the whole profile as in the desktop SDK.
add_custom_target(link_fixture_headers ALL
    COMMAND $<TARGET_FILE:${generator}>
        --input "${CMAKE_CURRENT_SOURCE_DIR}/messages" --input "${VINC_LINK_BUILTINS}"
        --output "${codec_output}" --link-codec "${limits}"
    BYPRODUCTS "${codec_output}/GimbalState.hpp" "${codec_output}/UserExampleItem.hpp"
        "${codec_output}/UserExampleFrame.hpp" "${codec_output}/codec-1.hpp"
    DEPENDS ${generator} "${limits}"
    VERBATIM)
add_library(vinc_link_fixtures INTERFACE)
add_library(vinc_link::fixtures ALIAS vinc_link_fixtures)
add_dependencies(vinc_link_fixtures link_fixture_headers)
target_compile_features(vinc_link_fixtures INTERFACE cxx_std_17)
target_include_directories(vinc_link_fixtures INTERFACE "${include_root}")

if(BUILD_TESTING AND CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    if(COMMAND add_message_dir)
        add_message_dir("${CMAKE_CURRENT_SOURCE_DIR}/messages")
    endif()
    add_subdirectory(tests)
endif()
