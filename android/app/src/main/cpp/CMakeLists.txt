cmake_minimum_required(VERSION 3.22.1)
project(fastcontrol_screen C)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../../../../src/screen/core screen_core_build)

add_library(fastcontrol_screen SHARED
    md_jni.c
)

target_include_directories(fastcontrol_screen PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../include
)

target_compile_options(fastcontrol_screen PRIVATE
    -std=c17
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wconversion
    -Werror
    -fstack-protector-strong
)

target_link_options(fastcontrol_screen PRIVATE
    -Wl,-z,max-page-size=16384
)

target_link_libraries(fastcontrol_screen PRIVATE
    screen_core
    android
    log
)
