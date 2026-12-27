cmake_minimum_required(VERSION 3.24)
project(Mikanitt-VI-Custom-Stations LANGUAGES C CXX)

option(BUILD_TESTS "Build offline unit tests" ON)

if(NOT CMAKE_PREFIX_PATH)
    set(CMAKE_PREFIX_PATH "D:/Juegos/GTA/VI/VISE-Offline-Luau-0.1.0-windows-x64")
endif()

find_package(VISE 0.1 CONFIG REQUIRED)

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(minhook STATIC
    third_party/minhook/src/buffer.c
    third_party/minhook/src/hook.c
    third_party/minhook/src/trampoline.c
    third_party/minhook/src/hde/hde64.c
)
target_include_directories(minhook PUBLIC third_party/minhook/include)
if(MSVC)
    target_compile_options(minhook PRIVATE /W0)
endif()

add_library(audio_codecs STATIC
    src/audio/decoders_impl.c
    third_party/stb_vorbis.c
)
target_include_directories(audio_codecs PUBLIC third_party)
if(MSVC)
    target_compile_options(audio_codecs PRIVATE /W0)
endif()

add_library(mika_core STATIC
    src/core/utf_utils.cpp
    src/core/json_lite.cpp
    src/core/tag_reader.cpp
    src/core/station_loader.cpp
    src/audio/audio_decoder.cpp
    src/audio/audio_bus.cpp
    src/audio/radio_manager.cpp
)
target_compile_features(mika_core PUBLIC cxx_std_20)
target_include_directories(mika_core PUBLIC src third_party)
target_link_libraries(mika_core PUBLIC audio_codecs mfplat mfreadwrite mfuuid propsys ole32 shell32)
if(MSVC)
    target_compile_options(mika_core PRIVATE /W4 /permissive- /utf-8 /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX)
endif()

add_library(Mikanitt-VI-Custom-Stations MODULE
    src/game/game_hooks_common.cpp
    src/game/wheel_inject.cpp
    src/game/meta_text_song.cpp
    src/game/native_audio.cpp
    src/game/world_mix.cpp
    src/ui/station_logos.cpp
    src/plugin.cpp
    src/default_logo.rc
)
target_compile_features(Mikanitt-VI-Custom-Stations PRIVATE cxx_std_20)
target_link_libraries(Mikanitt-VI-Custom-Stations PRIVATE
    mika_core
    minhook
    vise::sdk_cpp
    windowscodecs
    user32
    shlwapi
)
if(MSVC)
    target_compile_options(Mikanitt-VI-Custom-Stations PRIVATE /W4 /permissive- /utf-8 /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX)
endif()
set_target_properties(Mikanitt-VI-Custom-Stations PROPERTIES
    PREFIX ""
    SUFFIX ".asi"
)
add_custom_command(TARGET Mikanitt-VI-Custom-Stations POST_BUILD
    COMMAND ${CMAKE_COMMAND}
        "-DCONFIG=$<CONFIG>"
        "-DSRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTARGET_FILE=$<TARGET_FILE:Mikanitt-VI-Custom-Stations>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/stage_release.cmake"
)
add_custom_command(TARGET Mikanitt-VI-Custom-Stations POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/install-Mikanitt-VI-Custom-Stations.bat"
        "$<TARGET_FILE_DIR:Mikanitt-VI-Custom-Stations>/install-Mikanitt-VI-Custom-Stations.bat"
)

if(BUILD_TESTS)
    enable_testing()

    add_executable(test_json_and_loader tests/test_json_and_loader.cpp)
    target_link_libraries(test_json_and_loader PRIVATE mika_core)
    if(MSVC)
        target_compile_options(test_json_and_loader PRIVATE /W4 /permissive- /utf-8 /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX)
    endif()
    add_test(NAME json_and_loader COMMAND test_json_and_loader)

    add_executable(test_audio_pipeline tests/test_audio_pipeline.cpp)
    target_link_libraries(test_audio_pipeline PRIVATE mika_core)
    if(MSVC)
        target_compile_options(test_audio_pipeline PRIVATE /W4 /permissive- /utf-8 /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX)
    endif()
    add_test(NAME audio_pipeline COMMAND test_audio_pipeline)
endif()
