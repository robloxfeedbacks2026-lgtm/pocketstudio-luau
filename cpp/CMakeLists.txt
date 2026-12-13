cmake_minimum_required(VERSION 3.22.1)
project(pocketstudio_luau LANGUAGES C CXX)

include(FetchContent)
set(LUAU_BUILD_CLI OFF CACHE BOOL "" FORCE)
set(LUAU_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LUAU_BUILD_WEB OFF CACHE BOOL "" FORCE)
set(LUAU_BUILD_SHARED OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    Luau
    GIT_REPOSITORY https://github.com/luau-lang/luau.git
    GIT_TAG master
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(Luau)

add_library(pocketstudio_luau SHARED luau_jni.cpp)
target_compile_features(pocketstudio_luau PRIVATE cxx_std_17)
target_link_libraries(pocketstudio_luau PRIVATE Luau.VM Luau.Compiler android log)
