# End-to-end check of `--dump-dir` / `--dump-frames` (STATUS.md M3.4, DECISIONS.md "GS local
# memory"): ps2sdk's graph sample, 100% interpreter, runs to `--frames 4`; every VBLANK start
# 1..4 leaves frame_000N.png (640x448 RGB, stored deflate: fixed size), `--dump-frames 2,4`
# leaves exactly those two, and the bytes are identical run to run and to the full dump.
#
#   cmake -DRECOMP=<recomp exe> -DROOT=<checkout> -DOUT=<dir> -P tests/e2e/frame_dump.cmake
#
# graph draws its sprites through the GS, which has no rasterizer before M3.5, so the dumped
# frames show the display circuit reading an untouched (black) frame buffer; this test is about
# the dump path, numbering and determinism, not about pixels.
cmake_minimum_required(VERSION 3.25)

foreach(v RECOMP ROOT OUT)
  if(NOT DEFINED ${v})
    message(FATAL_ERROR "frame_dump.cmake: -D${v}=... is required")
  endif()
endforeach()

set(elf "${ROOT}/tests/elf/bin/samples/graph.elf")
set(out "${OUT}")
set(binary "${out}/graph/x86_64-linux/graph")
file(REMOVE_RECURSE "${out}/d1" "${out}/d2" "${out}/d3")
file(MAKE_DIRECTORY "${out}")

execute_process(
  COMMAND "${RECOMP}" build "${elf}" --platform ps2 --target x86_64-linux --out "${out}" --no-package
          --rounds 1 --no-translate --profile-frames 4
  RESULT_VARIABLE build_rc
  OUTPUT_VARIABLE build_out
  ERROR_VARIABLE build_err)
if(NOT build_rc EQUAL 0 OR NOT EXISTS "${binary}")
  message(FATAL_ERROR "recomp build graph exited ${build_rc}\n--- stdout ---\n${build_out}\n--- stderr ---\n${build_err}")
endif()

function(run_graph dir)
  execute_process(
    COMMAND "${binary}" --headless --no-translate --frames 4 --dump-dir "${out}/${dir}" ${ARGN}
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE o
    ERROR_VARIABLE e
    TIMEOUT 300)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "graph --dump-dir ${dir} exited ${rc}\n--- stderr ---\n${e}")
  endif()
endfunction()

run_graph(d1)
run_graph(d2)
run_graph(d3 --dump-frames 2,4)

set(problems "")
# 640 x 448 RGB with filter bytes = 860,608 raw bytes in 14 stored blocks: signature 8 + IHDR 25
# + IDAT (12 + zlib 2 + 14 * 5 + 860608 + 4) + IEND 12 = 860741 bytes.
foreach(n 1 2 3 4)
  set(f "${out}/d1/frame_000${n}.png")
  if(NOT EXISTS "${f}")
    string(APPEND problems "missing ${f}\n")
    continue()
  endif()
  file(SIZE "${f}" size)
  if(NOT size EQUAL 860741)
    string(APPEND problems "${f} is ${size} bytes (want 860741)\n")
  endif()
  file(SHA256 "${f}" h1)
  file(SHA256 "${out}/d2/frame_000${n}.png" h2)
  if(NOT h1 STREQUAL h2)
    string(APPEND problems "frame ${n} differs between two runs\n")
  endif()
endforeach()
file(GLOB d1_files "${out}/d1/*")
list(LENGTH d1_files n1)
if(NOT n1 EQUAL 4)
  string(APPEND problems "d1 holds ${n1} files (want 4)\n")
endif()
file(GLOB d3_files RELATIVE "${out}/d3" "${out}/d3/*")
list(SORT d3_files)
if(NOT d3_files STREQUAL "frame_0002.png;frame_0004.png")
  string(APPEND problems "--dump-frames 2,4 wrote '${d3_files}'\n")
endif()
foreach(n 2 4)
  file(SHA256 "${out}/d1/frame_000${n}.png" h1)
  file(SHA256 "${out}/d3/frame_000${n}.png" h3)
  if(NOT h1 STREQUAL h3)
    string(APPEND problems "frame ${n} differs between the full and the selected dump\n")
  endif()
endforeach()
if(problems)
  message(FATAL_ERROR "frame dump:\n${problems}")
endif()
message(STATUS "e2e frame dump: frames 1-4 written, deterministic, --dump-frames selects")
