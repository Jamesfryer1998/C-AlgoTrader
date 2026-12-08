# Overnight trading (overnight_app): does holding or trading through the 23/5 night session pay?
file(GLOB SOURCES CONFIGURE_DEPENDS *.cpp)

add_library(overnight_lib ${SOURCES})

target_link_libraries(overnight_lib
    pairs_lib
    nlohmann_json)
