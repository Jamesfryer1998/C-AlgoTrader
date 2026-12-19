# The 04:00 restart (four_am_app): does the pre-market's opening burst overshoot the night's price?
file(GLOB SOURCES CONFIGURE_DEPENDS *.cpp)

add_library(four_am_lib ${SOURCES})

target_link_libraries(four_am_lib
    night_signals_lib
    nlohmann_json)
