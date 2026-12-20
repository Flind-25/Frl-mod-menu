cmake_minimum_required(VERSION 3.18)
project(flindphys CXX)

add_library(flindphys SHARED main.cpp)
target_compile_options(flindphys PRIVATE -O2 -fvisibility=hidden -fno-exceptions)
target_link_libraries(flindphys log)
set_target_properties(flindphys PROPERTIES LINK_FLAGS "-Wl,--exclude-libs,ALL")
