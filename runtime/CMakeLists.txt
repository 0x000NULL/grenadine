# recomp_runtime: Ctx, memory helpers, dispatch loop, trace recorder, main() stub. Compiled into
# every generated game; the host tool links it only for unit tests.
file(GLOB_RECURSE RECOMP_RUNTIME_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp)
list(FILTER RECOMP_RUNTIME_SOURCES EXCLUDE REGEX "/main_stub\\.cpp$")
add_library(recomp_runtime STATIC ${RECOMP_RUNTIME_SOURCES})
target_include_directories(recomp_runtime PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(recomp_runtime PUBLIC recomp_ps2)
recomp_strict(recomp_runtime)
