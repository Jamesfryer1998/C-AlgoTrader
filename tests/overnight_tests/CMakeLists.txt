file(GLOB SOURCES CONFIGURE_DEPENDS *.cpp)
add_executable(overnight_tests ${SOURCES})

target_link_libraries(overnight_tests
    overnight_lib
    gtest_main
    nlohmann_json
)

target_include_directories(overnight_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/tests
)

include(GoogleTest)
gtest_discover_tests(overnight_tests)
