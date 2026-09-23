# Included by the CMakeLists.txt that stage 5 (link) generates under out/<title>/. Builds one
# generated game: the emitted translation units + runtime + PS2 platform module + main stub.
#
#   include(${RECOMP_ROOT}/cmake/game.cmake)
#   recomp_game(hello SOURCES gen/image.cpp gen/dispatch_table.cpp gen/fn_00100000.cpp ...)
#
# RECOMP_ROOT must point at the recomp checkout. The target toolchain comes from
# CMAKE_TOOLCHAIN_FILE (cmake/toolchain-<triple>.cmake), passed by the link stage.
if(NOT DEFINED RECOMP_ROOT)
  message(FATAL_ERROR "RECOMP_ROOT is not set")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
set(RECOMP_TESTS OFF CACHE BOOL "" FORCE)
set(RECOMP_DISC OFF CACHE BOOL "" FORCE)

include(${RECOMP_ROOT}/cmake/strict.cmake)
add_subdirectory(${RECOMP_ROOT}/platforms/ps2 ${CMAKE_BINARY_DIR}/recomp_ps2)
add_subdirectory(${RECOMP_ROOT}/runtime ${CMAKE_BINARY_DIR}/recomp_runtime)
# Both libraries publish `${CMAKE_SOURCE_DIR}/src` and `${CMAKE_SOURCE_DIR}/runtime/include`,
# which is the recomp checkout in the host build but out/<title>/ here; re-anchor them on
# RECOMP_ROOT so common/types.h and recomp/*.h resolve in the generated project.
target_include_directories(recomp_ps2 PUBLIC ${RECOMP_ROOT}/src ${RECOMP_ROOT}/runtime/include)
target_include_directories(recomp_runtime PUBLIC ${RECOMP_ROOT}/src)

function(recomp_game name)
  cmake_parse_arguments(RG "" "" "SOURCES" ${ARGN})
  # The fallback interpreter (platforms/ps2) shares the R5900 decoder with the lifter; in the host
  # tool it comes from recomp_core, which a game never links, so the decoder TU is compiled here.
  add_executable(${name} ${RG_SOURCES}
    ${RECOMP_ROOT}/runtime/src/main_stub.cpp
    ${RECOMP_ROOT}/src/lift/r5900/decode.cpp)
  target_include_directories(${name} PRIVATE
    ${RECOMP_ROOT}/runtime/include
    ${RECOMP_ROOT}/platforms/ps2/include
    ${RECOMP_ROOT}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/gen)
  target_link_libraries(${name} PRIVATE recomp_runtime recomp_ps2)
  # Generated code: literal per-instruction semantics; never let the host compiler fuse, reassociate
  # or assume fast-math. Warnings stay on but generated TUs are not -Werror (they are machine
  # output; a warning there is a bug report against the emitter, filed by the e2e test).
  target_compile_options(${name} PRIVATE
    -O2 -fno-strict-aliasing -ffp-contract=off -frounding-math -fno-fast-math
    -Wall -Wextra -Wno-unused-parameter -Wno-unused-variable -Wno-unused-label
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    target_compile_options(${name} PRIVATE -msse4.1)
  endif()
  if(WIN32)
    target_link_options(${name} PRIVATE -static -static-libgcc -static-libstdc++)
  endif()
endfunction()
