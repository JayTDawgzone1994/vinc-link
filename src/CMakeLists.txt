# Limit the EH flag change to the C++17 runtime, never the SDK or parent.
if(MSVC)
    string(REPLACE "/EHsc" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
endif()
add_library(vinc_link_core STATIC wire.cpp endpoint.cpp host.cpp device.cpp)
add_library(vinc_link::core ALIAS vinc_link_core)
vinc_link_freestanding(vinc_link_core)
set_target_properties(vinc_link_core PROPERTIES EXPORT_NAME core POSITION_INDEPENDENT_CODE ON)
target_compile_features(vinc_link_core PUBLIC cxx_std_17)
target_include_directories(vinc_link_core PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
