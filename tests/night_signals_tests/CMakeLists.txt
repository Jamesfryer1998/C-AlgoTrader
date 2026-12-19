file(GLOB SOURCES CONFIGURE_DEPENDS *.cpp)
add_executable(night_signals_tests ${SOURCES})

target_link_libraries(night_signals_tests
    night_signals_lib
    gtest_main
    nlohmann_json
)

target_include_directories(night_signals_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/tests
)

include(GoogleTest)
gtest_discover_tests(night_signals_tests)
