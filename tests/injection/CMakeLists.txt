set(base "${PROJECT_SOURCE_DIR}/docs/vectors/VINC-Link-Vectors-v0.2.json")
set(traces "${CMAKE_CURRENT_BINARY_DIR}/traces.inc")
add_custom_command(
    OUTPUT "${traces}"
    COMMAND Python3::Interpreter -B "${CMAKE_CURRENT_SOURCE_DIR}/traces.py" "${base}" "${traces}"
    DEPENDS traces.py "${CMAKE_CURRENT_SOURCE_DIR}/../wire/fixtures.py" "${base}"
    VERBATIM)

add_executable(link_injection manual.cpp "${traces}")
target_include_directories(link_injection PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(link_injection PRIVATE vinc_link::core)
if(VINC_LINK_GENERATE)
    target_link_libraries(link_injection PRIVATE vinc_link::fixtures)
    target_compile_definitions(link_injection PRIVATE LINK_GENERATED)
endif()
vinc_link_freestanding(link_injection)
add_test(NAME link.injection COMMAND link_injection)
set_tests_properties(link.injection PROPERTIES TIMEOUT 15)
