# recomp_ps2: everything PS2-specific (guest float, fallback interpreter, MMIO, kernel HLE).
# Linked into the host tool (for lift/emit semantics and the interpreter tests) and into every
# generated game (via cmake/game.cmake).
file(GLOB_RECURSE RECOMP_PS2_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp)
add_library(recomp_ps2 STATIC ${RECOMP_PS2_SOURCES})
target_include_directories(recomp_ps2 PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/src
  ${CMAKE_SOURCE_DIR}/runtime/include)
recomp_strict(recomp_ps2)
