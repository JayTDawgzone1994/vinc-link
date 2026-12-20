set(vector_dir "${PROJECT_SOURCE_DIR}/docs/vectors")
set(generated "${CMAKE_CURRENT_BINARY_DIR}/wire_vectors.inc")
add_custom_command(
    OUTPUT "${generated}"
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/fixtures.py" "${vector_dir}" "${generated}"
    DEPENDS fixtures.py
        "${vector_dir}/VINC-Link-Vectors-v0.2.json"
        "${vector_dir}/VINC-Link-Recovery-v0.2-r1.json"
    VERBATIM)

add_executable(vinc_link_wire_test wire_test.cpp "${generated}")
target_include_directories(vinc_link_wire_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(vinc_link_wire_test PRIVATE vinc_link::core)
vinc_link_freestanding(vinc_link_wire_test)
add_test(NAME link.wire COMMAND vinc_link_wire_test)
set_tests_properties(link.wire PROPERTIES TIMEOUT 15)
