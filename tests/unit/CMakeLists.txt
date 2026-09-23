file(GLOB RECOMP_TEST_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/*.cpp)
add_executable(recomp_tests ${RECOMP_TEST_SOURCES})
target_include_directories(recomp_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# recomp_core again after recomp_runtime: the runtime's determinism hash needs src/common's SHA-256,
# which the host build keeps in recomp_core (runtime/CMakeLists.txt).
target_link_libraries(recomp_tests PRIVATE recomp_core recomp_ps2 recomp_runtime recomp_core doctest)
recomp_strict(recomp_tests)
if(RECOMP_DISC)
  target_compile_definitions(recomp_tests PRIVATE RECOMP_DISC=1)
endif()
add_test(NAME unit COMMAND recomp_tests)
set_tests_properties(unit PROPERTIES LABELS unit)
