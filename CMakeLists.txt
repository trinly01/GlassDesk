cmake_minimum_required(VERSION 3.24)
project(GlassDesk VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
    message(FATAL_ERROR "GlassDesk currently targets Windows only")
endif()

add_compile_definitions(
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

if(MSVC)
    add_compile_options(/W4 /permissive- /EHsc)
endif()

add_library(glassdesk-core STATIC
    src/core/crc32.cpp
    src/core/protocol.cpp
)

target_include_directories(glassdesk-core PUBLIC src)

add_library(glassdesk-platform STATIC
    src/display/virtual_display_backend.cpp
    src/hid/hid_device.cpp
    src/hid/hid_enumeration.cpp
    src/hid/xreal_device.cpp
    src/platform/dxgi_topology.cpp
)

target_include_directories(glassdesk-platform PUBLIC src)
target_link_libraries(glassdesk-platform PUBLIC glassdesk-core PRIVATE hid setupapi dxgi)

add_library(glassdesk-render STATIC
    src/render/d3d11_backend.cpp
    src/render/scene_renderer.cpp
    src/tracking/imu_tracker.cpp
    src/capture/desktop_duplication.cpp
)

target_include_directories(glassdesk-render PUBLIC src)
target_link_libraries(glassdesk-render PUBLIC glassdesk-platform PRIVATE d3d11 d3dcompiler dxgi)

add_executable(glassdesk-probe src/probe/main.cpp)
target_link_libraries(glassdesk-probe PRIVATE glassdesk-platform)

add_executable(glassdesk WIN32 src/app/main.cpp src/app/glassdesk.rc)
target_link_libraries(glassdesk PRIVATE glassdesk-render shell32)

add_executable(glassdesk-imudump src/app/imu_dump.cpp)
target_link_libraries(glassdesk-imudump PRIVATE glassdesk-render)

add_executable(glassdesk-tests tests/test_protocol.cpp)
target_link_libraries(glassdesk-tests PRIVATE glassdesk-core)

add_executable(glassdesk-tracking-tests tests/test_tracking.cpp)
target_link_libraries(glassdesk-tracking-tests PRIVATE glassdesk-core)

include(CTest)
if(BUILD_TESTING)
    add_test(NAME protocol COMMAND glassdesk-tests)
    add_test(NAME tracking COMMAND glassdesk-tracking-tests)
    add_test(NAME layout COMMAND glassdesk-layout-tests)
endif()

add_executable(glassdesk-layout-tests tests/test_layout.cpp)
target_link_libraries(glassdesk-layout-tests PRIVATE glassdesk-render)

add_executable(glassdesk-vddsetup src/setup/create_root_device.cpp)
target_link_libraries(glassdesk-vddsetup PRIVATE setupapi newdev)
