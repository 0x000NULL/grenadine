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
  # End to end (STATUS.md 14-16): hello.elf -> `recomp build` -> native binary -> stdout == expected,
  # translated, 100%-interpreter, and through the profile loop to a fixed point (+ verify +
  # package). The game is built by stage 5 with the plain gcc toolchain file, never with this
  # tree's sanitizer flags. ${CMAKE_BINARY_DIR}/e2e keeps every artifact on the build volume.
  foreach(mode default notranslate loop)
    set(_e2e_name e2e_hello_linux)
    if(NOT mode STREQUAL "default")
      string(APPEND _e2e_name "_${mode}")
    endif()
    add_test(NAME ${_e2e_name}
      COMMAND ${CMAKE_COMMAND} -DRECOMP=$<TARGET_FILE:recomp> -DROOT=${CMAKE_SOURCE_DIR}
              -DMODE=${mode} -DOUT=${CMAKE_BINARY_DIR}/e2e -P ${CMAKE_SOURCE_DIR}/tests/e2e/hello.cmake)
    set_tests_properties(${_e2e_name} PROPERTIES LABELS e2e TIMEOUT 600)
  endforeach()
endif()
