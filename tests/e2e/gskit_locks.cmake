# gsKit regression locks (DECISIONS #42, #47): the gate rows whose reference is recomp's own golden
# hashes need no Play! image, so `make check` runs them: coverflow (frames 10..129, whole-frame PNG
# sha256) and hires-teapot (frames 64..183, the pixels right of hires's SSIM strip: the teapot and
# the checker boxes). Interp builds, the gate's own recomp + compare steps (tools/gskit-gate.py), with
# its outputs under OUT. A lock, not a proof: it fails on any pixel change, intended or not.
#
#   cmake -DRECOMP=<recomp exe> -DROOT=<checkout> -DOUT=<dir> -P tests/e2e/gskit_locks.cmake
cmake_minimum_required(VERSION 3.25)

foreach(v RECOMP ROOT OUT)
  if(NOT DEFINED ${v})
    message(FATAL_ERROR "gskit_locks.cmake: -D${v}=... is required")
  endif()
endforeach()
find_program(PYTHON3 python3 REQUIRED)
file(REMOVE_RECURSE "${OUT}")
file(MAKE_DIRECTORY "${OUT}")
set(env ${CMAKE_COMMAND} -E env RECOMP=${RECOMP} GATE_BUILD=${OUT}/build GATE_RUNS=${OUT}/runs)
foreach(step recomp compare)
  execute_process(
    COMMAND ${env} ${PYTHON3} ${ROOT}/tools/gskit-gate.py ${step} interp --jobs 2 coverflow hires-teapot
    RESULT_VARIABLE rc OUTPUT_VARIABLE o ERROR_VARIABLE e)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "gskit locks: ${step} exited ${rc}\n--- stdout ---\n${o}\n--- stderr ---\n${e}")
  endif()
endforeach()
file(REMOVE_RECURSE "${OUT}")  # 240 frame PNGs: do not leave them on the build volume
message(STATUS "e2e gskit locks: coverflow + hires-teapot match tests/golden/gskit\n${o}")
