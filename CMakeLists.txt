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
add_subdirectory(tools/fuzz)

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
  # ps2autotests through the kernel + SIF + IOP HLE (STATUS.md M1.2): printf must reach stdout
  # byte-exact. Interpreter only here (a translated autotest build takes ~6 min at -j3). Both are
  # upstream-prebuilt ELFs, the conformance set (DECISIONS.md #11, M1.12).
  foreach(_at ee/muldiv ee/branch)
    get_filename_component(_at_name "${_at}" NAME)
    add_test(NAME e2e_autotests_${_at_name}
      COMMAND ${CMAKE_COMMAND} -DRECOMP=$<TARGET_FILE:recomp>
              -DELF=${CMAKE_SOURCE_DIR}/tests/elf/bin/autotests/${_at}.elf
              -DEXPECTED=${CMAKE_SOURCE_DIR}/tests/elf/bin/autotests/${_at}.expected
              -DMODE=notranslate -DOUT=${CMAKE_BINARY_DIR}/e2e/autotests/${_at}
              -P ${CMAKE_SOURCE_DIR}/tests/e2e/autotest.cmake)
    set_tests_properties(e2e_autotests_${_at_name} PROPERTIES LABELS e2e TIMEOUT 600)
  endforeach()
  # Conformance floor (STATUS.md M1.3): `recomp verify --autotests` in interp mode over all 24
  # conformance ELFs; fails when the pass count drops below tests/elf/bin/autotests/INTERP_FLOOR.
  add_test(NAME autotests_interp_gate
    COMMAND ${CMAKE_COMMAND} -DRECOMP=$<TARGET_FILE:recomp>
            -DDIR=${CMAKE_SOURCE_DIR}/tests/elf/bin/autotests
            -DFLOOR=${CMAKE_SOURCE_DIR}/tests/elf/bin/autotests/INTERP_FLOOR
            -DOUT=${CMAKE_BINARY_DIR}/e2e/autotests-gate
            -P ${CMAKE_SOURCE_DIR}/tests/e2e/autotests_gate.cmake)
  set_tests_properties(autotests_interp_gate PROPERTIES LABELS e2e TIMEOUT 3000)
  # host: fileio (STATUS.md M2.4): ps2sdk's libcglue/regress must pass all 14 of its stdio
  # self-checks against a copy of tests/elf/bin/samples/host, interpreter only (the sample never
  # exits; its profile run stops at the --profile-frames budget, tests/e2e/regress.cmake).
  add_test(NAME e2e_samples_regress
    COMMAND ${CMAKE_COMMAND} -DRECOMP=$<TARGET_FILE:recomp> -DROOT=${CMAKE_SOURCE_DIR}
            -DMODE=notranslate -DOUT=${CMAKE_BINARY_DIR}/e2e/samples/regress
            -P ${CMAKE_SOURCE_DIR}/tests/e2e/regress.cmake)
  set_tests_properties(e2e_samples_regress PROPERTIES LABELS e2e TIMEOUT 900)
  # Frame dump (STATUS.md M3.4): graph.elf to --frames 4 with --dump-dir writes frame_0001..4.png,
  # byte-identical run to run; --dump-frames selects (tests/e2e/frame_dump.cmake).
  add_test(NAME e2e_frame_dump
    COMMAND ${CMAKE_COMMAND} -DRECOMP=$<TARGET_FILE:recomp> -DROOT=${CMAKE_SOURCE_DIR}
            -DOUT=${CMAKE_BINARY_DIR}/e2e/frame_dump -P ${CMAKE_SOURCE_DIR}/tests/e2e/frame_dump.cmake)
  set_tests_properties(e2e_frame_dump PROPERTIES LABELS e2e TIMEOUT 900)
  # gsKit frames (STATUS.md M3.6b): basic, cube, clut to --frames 120, two runs byte-identical and
  # equal to tests/golden/gskit/frames.sha256 (tests/e2e/gskit_frames.cmake; Play! gate:
  # tools/gskit-gate.sh).
  add_test(NAME e2e_gskit_frames
    COMMAND ${CMAKE_COMMAND} -DRECOMP=$<TARGET_FILE:recomp> -DROOT=${CMAKE_SOURCE_DIR}
            -DOUT=${CMAKE_BINARY_DIR}/e2e/gskit_frames -P ${CMAKE_SOURCE_DIR}/tests/e2e/gskit_frames.cmake)
  set_tests_properties(e2e_gskit_frames PROPERTIES LABELS e2e TIMEOUT 600)
  # gsKit regression locks (DECISIONS #47): the gate's golden-hash rows coverflow and hires-teapot,
  # which need no Play! image (tests/e2e/gskit_locks.cmake, tools/gskit-gate.py).
  add_test(NAME e2e_gskit_locks
    COMMAND ${CMAKE_COMMAND} -DRECOMP=$<TARGET_FILE:recomp> -DROOT=${CMAKE_SOURCE_DIR}
            -DOUT=${CMAKE_BINARY_DIR}/e2e/gskit_locks -P ${CMAKE_SOURCE_DIR}/tests/e2e/gskit_locks.cmake)
  set_tests_properties(e2e_gskit_locks PROPERTIES LABELS e2e TIMEOUT 900)
  # Scripted pad input (STATUS.md M4.1): padscript.elf + padscript.pad -> stdout == padscript.expected,
  # interpreter and translated (tests/e2e/pad_script.cmake, docs/pad-script.md).
  foreach(_pad_mode interp translated)
    add_test(NAME e2e_pad_script_${_pad_mode}
      COMMAND ${CMAKE_COMMAND} -DRECOMP=$<TARGET_FILE:recomp> -DROOT=${CMAKE_SOURCE_DIR}
              -DMODE=${_pad_mode} -DOUT=${CMAKE_BINARY_DIR}/e2e/pad_script -P ${CMAKE_SOURCE_DIR}/tests/e2e/pad_script.cmake)
    set_tests_properties(e2e_pad_script_${_pad_mode} PROPERTIES LABELS e2e TIMEOUT 1200)
  endforeach()
  # Audio (STATUS.md M4.2, DECISIONS #57): audtone (64 s of guest time), playwav, playwav2 through
  # the HLE audsrv, interpreter and translated: every --audio-wav dump non-silent, byte-identical
  # across runs and modes, no underrun (tests/e2e/audio.cmake, tools/wav-stats.py).
  add_test(NAME e2e_audio
    COMMAND ${CMAKE_COMMAND} -DRECOMP=$<TARGET_FILE:recomp> -DROOT=${CMAKE_SOURCE_DIR}
            -DOUT=${CMAKE_BINARY_DIR}/e2e/audio -P ${CMAKE_SOURCE_DIR}/tests/e2e/audio.cmake)
  set_tests_properties(e2e_audio PROPERTIES LABELS e2e TIMEOUT 2400)
  # Memory card (STATUS.md M4.3, DECISIONS #58): mctest (XMCSERV) in both modes and mctestold (old
  # MCSERV) in the interpreter on fresh card folders: stdout == expected, deterministic; then two
  # runs of mctest on one folder (persistence) and the save checked byte for byte on the host side
  # (tests/e2e/memcard.cmake).
  foreach(_mc_mode interp translated)
    add_test(NAME e2e_memcard_${_mc_mode}
      COMMAND ${CMAKE_COMMAND} -DRECOMP=$<TARGET_FILE:recomp> -DROOT=${CMAKE_SOURCE_DIR}
              -DMODE=${_mc_mode} -DOUT=${CMAKE_BINARY_DIR}/e2e/memcard -P ${CMAKE_SOURCE_DIR}/tests/e2e/memcard.cmake)
    set_tests_properties(e2e_memcard_${_mc_mode} PROPERTIES LABELS e2e TIMEOUT 1200)
  endforeach()
  # One clock in both modes (STATUS.md M4.5, DECISIONS #61, #68): clockmodes reads TIMER0 mid-block,
  # takes TIMER1 interrupts in a loop body and DMA completions scheduled by a CHCR store in the middle
  # of a block (review S1); interp and translated runs of one build must print
  # clockmodes.expected and write identical hash.json (tests/e2e/clock_modes.cmake).
  add_test(NAME e2e_clock_modes
    COMMAND ${CMAKE_COMMAND} -DRECOMP=$<TARGET_FILE:recomp> -DROOT=${CMAKE_SOURCE_DIR}
            -DOUT=${CMAKE_BINARY_DIR}/e2e/clock_modes -P ${CMAKE_SOURCE_DIR}/tests/e2e/clock_modes.cmake)
  set_tests_properties(e2e_clock_modes PROPERTIES LABELS e2e TIMEOUT 1200)
  # Gate scripts, offline (review S2/N8, DECISIONS #68): m4-gate.py --reuse-doom rejects a Doom gate
  # summary without Play! (P4) / the native rebuild (P0), from --skip-build, without strict state or
  # of another commit / recomp binary; each Windows check's scope holds its check-script generators.
  add_test(NAME gate_selftest
    COMMAND python3 -I ${CMAKE_SOURCE_DIR}/tests/gate/gate_selftest.py)
  set_tests_properties(gate_selftest PROPERTIES LABELS unit TIMEOUT 120 PASS_REGULAR_EXPRESSION "GATE_SELFTEST_OK")
  # Samples floor (STATUS.md M2.5/M2.6): `recomp verify --samples` in interp mode over every
  # tests/elf/bin/samples/<name>.elf with a .run spec: 3 --deterministic runs with identical
  # hash.json, stdout == .expected where one is frozen; fails below tests/elf/bin/samples/FLOOR.
  add_test(NAME samples_gate
    COMMAND ${CMAKE_COMMAND} -DRECOMP=$<TARGET_FILE:recomp>
            -DDIR=${CMAKE_SOURCE_DIR}/tests/elf/bin/samples
            -DFLOOR=${CMAKE_SOURCE_DIR}/tests/elf/bin/samples/FLOOR
            -DOUT=${CMAKE_BINARY_DIR}/e2e/samples-gate
            -P ${CMAKE_SOURCE_DIR}/tests/e2e/samples_gate.cmake)
  set_tests_properties(samples_gate PROPERTIES LABELS e2e TIMEOUT 1800)
  # Translator-vs-interpreter differential fuzzer (STATUS.md M1.8, DECISIONS.md #17): replay every
  # minimized regression case, then a fixed-seed smoke run, so every commit keeps parity.
  if(TARGET recomp_fuzz)
    add_test(NAME fuzz_regress
      COMMAND ${CMAKE_COMMAND} -DFUZZ=$<TARGET_FILE:recomp_fuzz> -DMODE=replay
              -DCASES=${CMAKE_SOURCE_DIR}/tests/unit/fuzz_regress
              -DOUT=${CMAKE_BINARY_DIR}/e2e/fuzz_regress -P ${CMAKE_SOURCE_DIR}/tests/e2e/fuzz_regress.cmake)
    add_test(NAME fuzz_smoke
      COMMAND ${CMAKE_COMMAND} -DFUZZ=$<TARGET_FILE:recomp_fuzz> -DMODE=smoke -DSEED=20260922 -DPER_BATCH=500
              -DOUT=${CMAKE_BINARY_DIR}/e2e/fuzz_smoke -P ${CMAKE_SOURCE_DIR}/tests/e2e/fuzz_regress.cmake)
    set_tests_properties(fuzz_regress fuzz_smoke PROPERTIES LABELS e2e TIMEOUT 1200)
  endif()
endif()
