cmake_minimum_required(VERSION 3.18)
project(cammod CXX)
set(CMAKE_CXX_STANDARD 17)

# Dobby di-build statis supaya tidak butuh file .so tambahan
set(DOBBY_GENERATE_SHARED OFF CACHE BOOL "" FORCE)
set(DOBBY_DEBUG OFF CACHE BOOL "" FORCE)
add_subdirectory(${CMAKE_SOURCE_DIR}/Dobby dobby)
include_directories(${CMAKE_SOURCE_DIR}/Dobby/include)

add_library(cammod SHARED cammod.cpp)
target_link_libraries(cammod dobby log dl)
