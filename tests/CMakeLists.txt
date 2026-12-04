# Unit tests. Each file is one executable registered with CTest; a test passes
# when main returns 0. No GPU, driver or elevation is required.

function(lumaidd_add_test name)
    add_executable(${name} ${ARGN})
    lumaidd_configure_target(${name})
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/common)
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES TIMEOUT 120)
endfunction()

set(LUMAIDD_DRIVER_DIR ${PROJECT_SOURCE_DIR}/driver)
set(LUMAIDD_SDK_SRC_DIR ${PROJECT_SOURCE_DIR}/sdk/src)

# protocol/
lumaidd_add_test(protocol_tests unit/protocol_tests.cpp)
target_link_libraries(protocol_tests PRIVATE lumaidd_protocol)

# driver/ (plain C++, no WDK)
lumaidd_add_test(frame_slot_tracker_tests unit/frame_slot_tracker_tests.cpp)
target_include_directories(frame_slot_tracker_tests PRIVATE ${LUMAIDD_DRIVER_DIR})
target_link_libraries(frame_slot_tracker_tests PRIVATE lumaidd_protocol)

lumaidd_add_test(driver_event_queue_tests unit/driver_event_queue_tests.cpp)
target_include_directories(driver_event_queue_tests PRIVATE ${LUMAIDD_DRIVER_DIR})

lumaidd_add_test(mode_state_tests unit/mode_state_tests.cpp)
target_include_directories(mode_state_tests PRIVATE ${LUMAIDD_DRIVER_DIR})
target_link_libraries(mode_state_tests PRIVATE lumaidd_protocol)

lumaidd_add_test(monitor_description_tests unit/monitor_description_tests.cpp
    ${LUMAIDD_DRIVER_DIR}/monitor_description.cpp)
target_include_directories(monitor_description_tests PRIVATE ${LUMAIDD_DRIVER_DIR})
target_link_libraries(monitor_description_tests PRIVATE lumaidd_protocol)

# sdk/
lumaidd_add_test(frame_client_tests unit/frame_client_tests.cpp)
target_include_directories(frame_client_tests PRIVATE ${LUMAIDD_SDK_SRC_DIR} ${LUMAIDD_DRIVER_DIR})
target_link_libraries(frame_client_tests PRIVATE lumaidd_client)

lumaidd_add_test(frame_receiver_tests unit/frame_receiver_tests.cpp)
target_include_directories(frame_receiver_tests PRIVATE ${LUMAIDD_SDK_SRC_DIR})
target_link_libraries(frame_receiver_tests PRIVATE lumaidd_client d3d11 dxgi)

lumaidd_add_test(display_tests unit/display_tests.cpp)
target_link_libraries(display_tests PRIVATE lumaidd_client user32)

lumaidd_add_test(device_tests unit/device_tests.cpp)
target_link_libraries(device_tests PRIVATE lumaidd_client)

# C interface of lumaidd.dll
if(TARGET lumaidd)
    lumaidd_add_test(c_api_tests unit/c_api_tests.cpp)
    target_link_libraries(c_api_tests PRIVATE lumaidd)
endif()
