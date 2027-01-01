cmake_minimum_required(VERSION 3.20)
project(ios_mirror_windows LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/W4 /permissive- /EHsc /utf-8 /MP)
    add_compile_definitions(UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()

set(COMMON_WIN_LIBS
    d3d11
    dxgi
    d2d1
    dwrite
    mfplat
    mf
    mfuuid
    mfreadwrite
    wmcodecdspuuid
    ws2_32
    avrt
    ole32
    uuid
    user32
    gdi32
    winmm
)

add_executable(ios_mirror_receiver
    src/receiver_main.cpp
    src/d3d11_renderer.cpp
    src/mf_decoder.cpp
    src/usbmux_client.cpp
    src/audio_player.cpp
)
target_include_directories(ios_mirror_receiver PRIVATE src)
target_link_libraries(ios_mirror_receiver PRIVATE ${COMMON_WIN_LIBS})

add_executable(test_sender
    src/test_sender.cpp
)
target_include_directories(test_sender PRIVATE src)
target_link_libraries(test_sender PRIVATE ${COMMON_WIN_LIBS})
