# recomp_runtime: Ctx, memory helpers, dispatch loop, trace recorder, main() stub. Compiled into
# every generated game; the host tool links it only for unit tests.
file(GLOB_RECURSE RECOMP_RUNTIME_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp)
list(FILTER RECOMP_RUNTIME_SOURCES EXCLUDE REGEX "/main_stub\\.cpp$")
# The determinism hash (src/state_hash.cpp) uses src/common's SHA-256. The host build compiles it
# into recomp_core, which the unit tests link next to this library; a game build (cmake/game.cmake,
# whose CMAKE_SOURCE_DIR is out/<title>) has no recomp_core, so there the runtime brings the file.
get_filename_component(_recomp_checkout "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
if(NOT EXISTS "${CMAKE_SOURCE_DIR}/src/common/sha256.cpp")
  list(APPEND RECOMP_RUNTIME_SOURCES "${_recomp_checkout}/src/common/sha256.cpp")
endif()
add_library(recomp_runtime STATIC ${RECOMP_RUNTIME_SOURCES})
target_include_directories(recomp_runtime PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(recomp_runtime PUBLIC recomp_ps2)
recomp_strict(recomp_runtime)
