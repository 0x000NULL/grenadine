# One clock in both modes (STATUS.md M4.5, DECISIONS.md #61): the own program clockmodes
# (tests/elf/ee/clockmodes.c) reads TIMER0 inside a basic block, takes TIMER1 interrupts inside a
# branch-free loop body, and takes toSPR DMA completion interrupts that a CHCR store schedules inside
# the rest of its own block (DECISIONS #68, review S1). One translated build (the profile loop, --rounds 2), then the same binary
# runs with --no-translate and without, --deterministic --hash-out, and the test requires
#   * stdout == clockmodes.expected in both modes, and
#   * hash.json identical apart from its "mode" header: every per-field record (cycle, state,
#     stdout) and the final state SHA-256,
# i.e. the guest saw the same clock and took its interrupts at the same instructions.
#
#   cmake -DRECOMP=<recomp exe> -DROOT=<checkout> -DOUT=<dir> -P tests/e2e/clock_modes.cmake
cmake_minimum_required(VERSION 3.25)

foreach(v RECOMP ROOT OUT)
  if(NOT DEFINED ${v})
    message(FATAL_ERROR "clock_modes.cmake: -D${v}=... is required")
  endif()
endforeach()

set(src "${ROOT}/tests/elf/bin/samples")
set(elf "${src}/clockmodes.elf")
set(expected "${src}/clockmodes.expected")
set(frames 60)
file(REMOVE_RECURSE "${OUT}")
file(MAKE_DIRECTORY "${OUT}/host")

execute_process(
  COMMAND "${RECOMP}" build "${elf}" --platform ps2 --target x86_64-linux --out "${OUT}/build" --no-package
          --jobs 3 --rounds 2 --profile-frames ${frames} --host-dir "${OUT}/host"
  RESULT_VARIABLE rc OUTPUT_VARIABLE build_out ERROR_VARIABLE build_err)
set(bin "${OUT}/build/clockmodes/x86_64-linux/clockmodes")
if(NOT rc EQUAL 0 OR NOT EXISTS "${bin}")
  message(FATAL_ERROR "recomp build clockmodes exited ${rc}\n--- stdout ---\n${build_out}\n--- stderr ---\n${build_err}")
endif()

file(READ "${expected}" want)
foreach(mode interp translated)
  set(args --headless --frames ${frames} --host-dir "${OUT}/host" --hash-out "${OUT}/${mode}.hash.json"
           --trace "${OUT}/${mode}.trace.json")
  if(mode STREQUAL "interp")
    list(APPEND args --no-translate)
  endif()
  execute_process(COMMAND "${bin}" ${args}
    RESULT_VARIABLE run_rc OUTPUT_VARIABLE got ERROR_VARIABLE err TIMEOUT 600)
  file(WRITE "${OUT}/${mode}.stdout" "${got}")
  if(NOT run_rc EQUAL 0)
    message(FATAL_ERROR "clockmodes (${mode}) exited ${run_rc}\n--- stdout ---\n${got}\n--- stderr ---\n${err}")
  endif()
  if(NOT got STREQUAL want)
    message(FATAL_ERROR "clockmodes (${mode}): stdout differs from ${expected}\n--- got ---\n${got}\n--- want ---\n${want}")
  endif()
  file(STRINGS "${OUT}/${mode}.hash.json" lines_${mode})
  list(POP_FRONT lines_${mode} header)  # {"format":...,"mode":"interp|translated",
  if(NOT header MATCHES "\"mode\":\"${mode}\"")
    message(FATAL_ERROR "clockmodes (${mode}): unexpected hash.json header '${header}'")
  endif()
endforeach()

# The translated run must really have run translated code.
file(READ "${OUT}/translated.trace.json" trace)
string(JSON translated GET "${trace}" cycles_translated)
if(translated EQUAL 0)
  message(FATAL_ERROR "clockmodes translated run executed no translated code:\n${trace}")
endif()

list(LENGTH lines_interp n_interp)
list(LENGTH lines_translated n_translated)
if(NOT n_interp EQUAL n_translated)
  message(FATAL_ERROR "clockmodes: hash.json has ${n_interp} lines in interp mode, ${n_translated} translated")
endif()
math(EXPR last "${n_interp} - 1")
foreach(i RANGE 0 ${last})
  list(GET lines_interp ${i} a)
  list(GET lines_translated ${i} b)
  if(NOT a STREQUAL b)
    message(FATAL_ERROR "clockmodes: interp and translated hash.json differ (first difference, line ${i} after the header):\n"
                        "  interp:     ${a}\n  translated: ${b}\n(${OUT}/interp.hash.json, ${OUT}/translated.hash.json)")
  endif()
endforeach()
message(STATUS "e2e clock modes: clockmodes stdout == expected in both modes; hash.json identical across modes "
               "(${n_interp} lines, translated cycles ${translated})")
