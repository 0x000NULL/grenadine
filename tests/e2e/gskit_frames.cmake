# gsKit frame regression (STATUS.md M3.6b): the cheap half of the M3 SSIM gate that needs no Play!
# image. basic, cube and clut (no host assets) are built 100% interpreter and each run twice
# (six runs, three at a time) to --frames 120 --deterministic with --dump-dir. Every frame 1..120 must be byte-identical
# between the two runs and match tests/golden/gskit/frames.sha256, so any rasterizer or GS timing
# change that moves a pixel fails here. The full comparison against Play! is tools/gskit-gate.sh.
#
#   cmake -DRECOMP=<recomp exe> -DROOT=<checkout> -DOUT=<dir> [-DUPDATE=ON] -P tests/e2e/gskit_frames.cmake
#
# -DUPDATE=ON rewrites the golden file from run 1 (after checking both runs agree). Do that only
# for an intended pixel change, and re-run tools/gskit-gate.sh basic cube clut to show it still
# passes the Play! gate.
cmake_minimum_required(VERSION 3.25)

foreach(v RECOMP ROOT OUT)
  if(NOT DEFINED ${v})
    message(FATAL_ERROR "gskit_frames.cmake: -D${v}=... is required")
  endif()
endforeach()

set(names basic cube clut)
set(frames 120)
set(golden "${ROOT}/tests/golden/gskit/frames.sha256")
file(REMOVE_RECURSE "${OUT}")  # a stale inventory.json from an interrupted run breaks the build
file(MAKE_DIRECTORY "${OUT}")

set(problems "")
set(actual "")
set(jobs "")
foreach(n IN LISTS names)
  execute_process(
    COMMAND "${RECOMP}" build "${ROOT}/tests/elf/bin/gskit/${n}.elf" --platform ps2 --target x86_64-linux
            --out "${OUT}" --no-package --rounds 1 --no-translate --profile-frames 1
    RESULT_VARIABLE rc OUTPUT_VARIABLE o ERROR_VARIABLE e)
  if(NOT rc EQUAL 0 OR NOT EXISTS "${OUT}/${n}/x86_64-linux/${n}")
    message(FATAL_ERROR "recomp build ${n} exited ${rc}\n--- stdout ---\n${o}\n--- stderr ---\n${e}")
  endif()
  file(REMOVE_RECURSE "${OUT}/${n}/d1" "${OUT}/${n}/d2")
  string(APPEND jobs "${n} d1\n${n} d2\n")
endforeach()
# All six runs, three at a time (the CPU budget of one build, CONTRIBUTING.md), keep this well under a minute.
file(WRITE "${OUT}/jobs.txt" "${jobs}")
execute_process(
  COMMAND sh -c "xargs -P 3 -L 1 sh -c '\"$0/$1/x86_64-linux/$1\" --headless --no-translate --frames ${frames} --deterministic --dump-dir \"$0/$1/$2\" > \"$0/$1/$2.log\" 2>&1 || { echo \"$1 $2 failed, see $0/$1/$2.log\"; exit 255; }' \"$0\" < \"$0/jobs.txt\""
          "${OUT}"
  RESULT_VARIABLE rc OUTPUT_VARIABLE o TIMEOUT 400)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "gskit frames: a --frames ${frames} run failed (${rc}): ${o}")
endif()

foreach(n IN LISTS names)
  foreach(i RANGE 1 ${frames})
    string(LENGTH "000${i}" len)
    math(EXPR start "${len} - 4")
    string(SUBSTRING "000${i}" ${start} 4 tag)
    set(f "frame_${tag}.png")
    if(NOT EXISTS "${OUT}/${n}/d1/${f}" OR NOT EXISTS "${OUT}/${n}/d2/${f}")
      string(APPEND problems "${n}/${f} missing\n")
      continue()
    endif()
    file(SHA256 "${OUT}/${n}/d1/${f}" h1)
    file(SHA256 "${OUT}/${n}/d2/${f}" h2)
    if(NOT h1 STREQUAL h2)
      string(APPEND problems "${n}/${f} differs between two runs\n")
    endif()
    string(APPEND actual "${h1}  ${n}/${f}\n")
  endforeach()
endforeach()
if(problems)
  message(FATAL_ERROR "gskit frames:\n${problems}")
endif()

if(UPDATE)
  file(WRITE "${golden}" "${actual}")
  message(STATUS "gskit frames: wrote ${golden}")
  return()
endif()
file(READ "${golden}" expected)
if(NOT actual STREQUAL expected)
  file(WRITE "${OUT}/frames.sha256" "${actual}")
  string(REPLACE "\n" ";" exp_lines "${expected}")
  string(REPLACE "\n" ";" act_lines "${actual}")
  set(diff "")
  set(count 0)
  foreach(line IN LISTS act_lines)
    if(line AND NOT line IN_LIST exp_lines)
      math(EXPR count "${count} + 1")
      if(count LESS_EQUAL 10)
        string(APPEND diff "  ${line}\n")
      endif()
    endif()
  endforeach()
  message(FATAL_ERROR "gskit frames: ${count} frame(s) differ from ${golden} (first 10 below; full list in "
                      "${OUT}/frames.sha256; intended change: re-run with -DUPDATE=ON and the Play! gate)\n${diff}")
endif()
file(REMOVE_RECURSE ${OUT})  # 720 frames x 860 KB: do not leave them on the build volume
message(STATUS "e2e gskit frames: basic, cube, clut x ${frames} frames, deterministic, match ${golden}")
