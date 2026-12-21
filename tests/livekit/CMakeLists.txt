cmake_minimum_required(VERSION 3.20)
project(avatar_livekit_tests LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 17)
find_package(LiveKit CONFIG REQUIRED)
find_package(Threads REQUIRED)
get_filename_component(ENGINE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
add_library(avatar_publisher STATIC
    ${ENGINE_ROOT}/app/server/livekit/publisher.cpp
    ${ENGINE_ROOT}/src/framework/io/json.cpp
    ${ENGINE_ROOT}/src/framework/io/filesystem.cpp
    ${ENGINE_ROOT}/src/framework/audio/wav_reader.cpp
    ${ENGINE_ROOT}/external/cJSON/cJSON.c)
target_include_directories(avatar_publisher PUBLIC ${ENGINE_ROOT}/include ${ENGINE_ROOT}/app/server/livekit PRIVATE ${ENGINE_ROOT}/external/cJSON)
target_link_libraries(avatar_publisher PUBLIC LiveKit::livekit Threads::Threads)
add_executable(avatar_livekit_test test.cpp)
target_link_libraries(avatar_livekit_test PRIVATE avatar_publisher)
enable_testing()
add_test(NAME avatar_livekit_test COMMAND avatar_livekit_test)
add_executable(avatar_pcm_input_test pcm_input_test.cpp)
target_include_directories(avatar_pcm_input_test PRIVATE ${ENGINE_ROOT}/app/server/livekit)
target_link_libraries(avatar_pcm_input_test PRIVATE Threads::Threads)
add_test(NAME avatar_pcm_input_test COMMAND avatar_pcm_input_test)
add_executable(avatar_native_idle_input_test native_idle_input_test.cpp)
target_include_directories(avatar_native_idle_input_test PRIVATE ${ENGINE_ROOT}/app/server/livekit)
target_link_libraries(avatar_native_idle_input_test PRIVATE Threads::Threads)
add_test(NAME avatar_native_idle_input_test COMMAND avatar_native_idle_input_test)
