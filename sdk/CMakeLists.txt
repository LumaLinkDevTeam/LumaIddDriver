# C++ client library (static) and lumaidd.dll (C ABI).

add_library(lumaidd_client STATIC
    src/device.cpp
    src/display.cpp
    src/frame_client.cpp
    src/frame_receiver.cpp
    src/frame_session.cpp
    src/texture_backend.cpp
)
target_include_directories(lumaidd_client PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(lumaidd_client
    PUBLIC lumaidd_protocol
    PRIVATE advapi32 d3d11 dxgi setupapi swdevice user32
)
lumaidd_configure_target(lumaidd_client)

if(LUMAIDD_BUILD_DLL)
    add_library(lumaidd SHARED dll/lumaidd.cpp dll/lumaidd.rc)
    target_include_directories(lumaidd PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_definitions(lumaidd PRIVATE LUMAIDD_BUILDING_DLL)
    target_link_libraries(lumaidd PRIVATE lumaidd_client)
    lumaidd_configure_target(lumaidd)
endif()

# Package layout: bin/ (lumaidd.dll), lib/ (import library and the C++
# static libraries, built with the static CRT), include/ (C and C++ headers).
if(LUMAIDD_INSTALL)
    if(LUMAIDD_BUILD_DLL)
        install(TARGETS lumaidd RUNTIME DESTINATION bin ARCHIVE DESTINATION lib)
        install(FILES $<TARGET_PDB_FILE:lumaidd> DESTINATION bin OPTIONAL)
    endif()
    install(TARGETS lumaidd_client lumaidd_protocol ARCHIVE DESTINATION lib)
    install(DIRECTORY include/ DESTINATION include)
    install(DIRECTORY ${PROJECT_SOURCE_DIR}/protocol/include/ DESTINATION include)
endif()
