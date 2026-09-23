# recomp_core: the eight pipeline stages (platform-agnostic by interface). Sources are globbed
# with CONFIGURE_DEPENDS so parallel work never fights over a file list.
file(GLOB_RECURSE RECOMP_CORE_SOURCES CONFIGURE_DEPENDS
  ${CMAKE_CURRENT_SOURCE_DIR}/common/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/ingest/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/discover/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/lift/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/emit/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/link/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/profile/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/verify/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/package/*.cpp
)
if(NOT RECOMP_DISC)
  list(FILTER RECOMP_CORE_SOURCES EXCLUDE REGEX "/ingest/disc/")
endif()

add_library(recomp_core STATIC ${RECOMP_CORE_SOURCES} common/version.cpp)
target_include_directories(recomp_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(recomp_core PUBLIC recomp_ps2)
recomp_strict(recomp_core)
# The checkout this tool was built from: a candidate for link::find_recomp_root() so a build tree
# outside the source tree (tools/verify-head.sh) still resolves cmake/game.cmake correctly.
target_compile_definitions(recomp_core PRIVATE RECOMP_BUILD_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
if(RECOMP_DISC)
  # ISO/CUE/CHD ingest (src/ingest/disc, vendored libchdr). RECOMP_DISC is the compile-time
  # switch the disc sources and their tests key on; it is defined only when the option is ON.
  target_link_libraries(recomp_core PUBLIC chdr)
  target_compile_definitions(recomp_core PUBLIC RECOMP_DISC=1)
endif()

# recomp: the command-line driver.
add_executable(recomp cli/main.cpp)
target_link_libraries(recomp PRIVATE recomp_core)
recomp_strict(recomp)
