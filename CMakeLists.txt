cmake_minimum_required(VERSION 3.18)
project(ffmod LANGUAGES C CXX ASM)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(DOBBY_GENERATE_SHARED OFF CACHE BOOL "" FORCE)
set(DOBBY_DEBUG OFF CACHE BOOL "" FORCE)
set(NearBranch ON CACHE BOOL "" FORCE)
set(Plugin.SymbolResolver OFF CACHE BOOL "" FORCE)
set(Plugin.ImportTableReplace OFF CACHE BOOL "" FORCE)
set(Plugin.Android.BionicLinkerUtil OFF CACHE BOOL "" FORCE)

add_subdirectory(third_party/Dobby)

add_library(ffmod SHARED
    src/main.cpp
)

target_include_directories(ffmod PRIVATE
    src
    third_party/Dobby/include
)

target_compile_options(ffmod PRIVATE
    -O2
    -fvisibility=hidden
)

target_link_libraries(ffmod
    dobby_static
    log
)
