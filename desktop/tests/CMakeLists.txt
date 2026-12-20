add_message_dir("${CMAKE_CURRENT_SOURCE_DIR}/../../generation/messages")
add_module(link_reader MODULE_TYPE_NAME LinkReader SOURCES reader.cpp)
add_module(link_source MODULE_TYPE_NAME LinkSource SOURCES source.cpp)
target_link_libraries(link_source PRIVATE vinc_link::desktop vinc_link::fixtures)

vinc_add_app(LinkDesktopProbe
    INSTANCE_NAME link-desktop-probe
    VINC_BUILD_CONFIG app.config)
add_test(NAME link.desktop
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/verify.py"
            "$<TARGET_FILE:LinkDesktopProbe>" "$<TARGET_FILE_NAME:link_reader>")
set_tests_properties(link.desktop PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
