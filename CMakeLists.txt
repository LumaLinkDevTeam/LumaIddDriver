cmake_minimum_required(VERSION 3.21)

# SDK (C++ client library, lumaidd.dll), tools and samples. The driver itself
# is built with MSBuild from LumaIddDriver.sln; see docs/building.md.
project(LumaIddDriver VERSION 0.1.0 LANGUAGES C CXX)

if(NOT WIN32)
    message(FATAL_ERROR "LumaIddDriver targets Windows only.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# When added with add_subdirectory, the host project decides the CRT, output
# directories and install contents; only lumaidd_client and lumaidd_protocol
# are built by default.
option(LUMAIDD_STATIC_CRT "Build with the static C runtime" ${PROJECT_IS_TOP_LEVEL})
option(LUMAIDD_BUILD_DLL "Build lumaidd.dll" ${PROJECT_IS_TOP_LEVEL})
option(LUMAIDD_BUILD_TOOLS "Build lumaidd-device and the samples" ${PROJECT_IS_TOP_LEVEL})
option(LUMAIDD_INSTALL "Generate install rules for the SDK package" ${PROJECT_IS_TOP_LEVEL})
option(LUMAIDD_BUILD_TESTS "Build the unit tests" ${PROJECT_IS_TOP_LEVEL})

if(LUMAIDD_BUILD_TOOLS AND NOT LUMAIDD_BUILD_DLL)
    message(FATAL_ERROR "LUMAIDD_BUILD_TOOLS requires LUMAIDD_BUILD_DLL.")
endif()

if(LUMAIDD_STATIC_CRT)
    # Static CRT: lumaidd.dll and the tools run without the Visual C++ redistributable.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
if(PROJECT_IS_TOP_LEVEL)
    # lumaidd.dll, the tools and the samples side by side, so they run from the build tree.
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
endif()

function(lumaidd_configure_target target)
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE NOMINMAX)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
    endif()
endfunction()

add_library(lumaidd_protocol STATIC protocol/src/pipe_protocol.cpp)
target_include_directories(lumaidd_protocol PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/protocol/include)
lumaidd_configure_target(lumaidd_protocol)

add_subdirectory(sdk)
if(LUMAIDD_BUILD_TOOLS)
    add_subdirectory(tools/lumaidd-device)
    add_subdirectory(samples/frame-capture)
endif()

if(LUMAIDD_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
