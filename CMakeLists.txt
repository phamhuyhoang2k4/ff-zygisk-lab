cmake_minimum_required(VERSION 3.18)
project(ffmod LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(ffmod SHARED
    src/main.cpp
    third_party/And64InlineHook/And64InlineHook.cpp
)

target_include_directories(ffmod PRIVATE
    src
    third_party/And64InlineHook
)

target_compile_options(ffmod PRIVATE
    -O2
    -fvisibility=hidden
    -Wno-error
)

target_link_libraries(ffmod
    log
)
