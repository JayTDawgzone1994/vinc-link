add_library(vinc_link_desktop INTERFACE)
add_library(vinc_link::desktop ALIAS vinc_link_desktop)
set_target_properties(vinc_link_desktop PROPERTIES EXPORT_NAME desktop)
target_compile_features(vinc_link_desktop INTERFACE cxx_std_23)
target_link_libraries(vinc_link_desktop INTERFACE vinc_link::core vinc::sdk)
target_include_directories(vinc_link_desktop INTERFACE
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
install(TARGETS vinc_link_desktop EXPORT vinc_link_targets)
install(DIRECTORY include/ DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")

if(BUILD_TESTING AND VINC_LINK_GENERATE AND CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
    add_subdirectory(tests)
endif()
