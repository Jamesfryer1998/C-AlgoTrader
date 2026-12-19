file(GLOB SOURCES CONFIGURE_DEPENDS *.cpp)
add_executable(four_am_tests ${SOURCES})

target_link_libraries(four_am_tests
    four_am_lib
    gtest_main
    nlohmann_json
)

target_include_directories(four_am_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/tests
)

include(GoogleTest)
gtest_discover_tests(four_am_tests)
