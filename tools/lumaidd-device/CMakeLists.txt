add_executable(lumaidd-device main.cpp)
target_link_libraries(lumaidd-device PRIVATE lumaidd)
lumaidd_configure_target(lumaidd-device)
install(TARGETS lumaidd-device RUNTIME DESTINATION bin)
