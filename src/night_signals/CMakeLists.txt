# Night signals (night_signals_app): does the 23/5 night tell us anything we can trade cheaply?
file(GLOB SOURCES CONFIGURE_DEPENDS *.cpp)

add_library(night_signals_lib ${SOURCES})

target_link_libraries(night_signals_lib
    overnight_lib
    nlohmann_json)
