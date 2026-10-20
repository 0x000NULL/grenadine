# recomp_fuzz: the translator-vs-interpreter differential fuzzer (STATUS.md M1.8, DECISIONS.md #17).
# A host tool: it lifts and emits cases with recomp_core, compiles the emitted code with the
# game flags into a shared object and dlopens it next to the runtime and the interpreter it is
# linked with. Linux only (dlopen, fork/exec); never cross-built, never part of a game.
if(CMAKE_CROSSCOMPILING OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  return()
endif()

add_executable(recomp_fuzz main.cpp gen.cpp state.cpp harness.cpp)
target_include_directories(recomp_fuzz PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# recomp_core again after recomp_ps2: the platform's audio output hashes with src/common's SHA-256,
# which the host build keeps in recomp_core (as tests/unit does).
target_link_libraries(recomp_fuzz PRIVATE recomp_core recomp_runtime recomp_ps2 recomp_core ${CMAKE_DL_LIBS})
# The loaded batch resolves the runtime (dispatch, memory/MMIO, ps2float, logging) from this
# executable, so its symbols are exported. The fuzzer runs the interpreter and the dispatcher, which
# reference everything emitted code calls; dlopen(RTLD_NOW) fails loudly if that ever changes.
set_target_properties(recomp_fuzz PROPERTIES ENABLE_EXPORTS ON)
recomp_strict(recomp_fuzz)

# Header snapshot: generated code is compiled against exactly the runtime/platform headers this
# binary was built with, not against the live tree (which may move under a long run: a Ctx
# layout change mid-run produced a flood of false differences once). Refreshed at every relink,
# which every header change triggers. The harness also checks sizeof(Ctx) and kAbiVersion of each
# loaded batch against its own (DECISIONS.md #17).
set(RECOMP_FUZZ_SNAPSHOT ${CMAKE_CURRENT_BINARY_DIR}/include_snapshot)
target_compile_definitions(recomp_fuzz PRIVATE RECOMP_FUZZ_SNAPSHOT="${RECOMP_FUZZ_SNAPSHOT}")
add_custom_command(TARGET recomp_fuzz POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E rm -rf ${RECOMP_FUZZ_SNAPSHOT}
  COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/runtime/include ${RECOMP_FUZZ_SNAPSHOT}/runtime/include
  COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/platforms/ps2/include ${RECOMP_FUZZ_SNAPSHOT}/platforms/ps2/include
  COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/src/common ${RECOMP_FUZZ_SNAPSHOT}/src/common
  VERBATIM)
