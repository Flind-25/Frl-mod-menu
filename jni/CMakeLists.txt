cmake_minimum_required(VERSION 3.18)
project(flindphys CXX)

include(FetchContent)
set(DOBBY_GENERATE_SHARED OFF CACHE BOOL "" FORCE)
set(DOBBY_DEBUG OFF CACHE BOOL "" FORCE)
set(Plugin.SymbolResolver OFF CACHE BOOL "" FORCE)
FetchContent_Declare(dobby
  GIT_REPOSITORY https://github.com/jmpews/Dobby.git
  GIT_TAG master
  GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(dobby)

add_library(flindphys SHARED main.cpp)
target_include_directories(flindphys PRIVATE ${dobby_SOURCE_DIR}/include)
target_compile_options(flindphys PRIVATE -O2 -fvisibility=hidden -fno-exceptions)
target_link_libraries(flindphys dobby log)
set_target_properties(flindphys PROPERTIES LINK_FLAGS "-Wl,--exclude-libs,ALL")
