cmake_minimum_required(VERSION 3.25)
project(recomp LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# Executables land at the build root (build/<preset>/recomp, recomp_tests).
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

option(RECOMP_DISC "Build ISO/CHD image ingest (vendored libchdr)" OFF)
option(RECOMP_TESTS "Build the unit tests" ON)

include(cmake/strict.cmake)

add_subdirectory(third_party)
add_subdirectory(platforms/ps2)
add_subdirectory(runtime)
add_subdirectory(src)

if(RECOMP_TESTS AND NOT CMAKE_CROSSCOMPILING)
  enable_testing()
  add_subdirectory(tests/unit)
endif()
