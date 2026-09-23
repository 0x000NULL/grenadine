# Differential fuzzer gate (STATUS.md M1.8, DECISIONS.md #17).
#
#   cmake -DFUZZ=<recomp_fuzz> -DMODE=replay -DCASES=<tests/unit/fuzz_regress> -DOUT=<dir> -P fuzz_regress.cmake
#   cmake -DFUZZ=<recomp_fuzz> -DMODE=smoke -DSEED=<n> -DPER_BATCH=<n> -DOUT=<dir> -P fuzz_regress.cmake
#
# replay: every minimized regression case (*.case) runs translated and interpreted from its stored
#         state; any difference fails.
# smoke:  one fixed-seed batch of freshly generated cases; any difference fails (the minimized
#         case is printed and left under OUT/cases/ to be added to tests/unit/fuzz_regress/).
# Both require the fuzzer's FUZZ_OK line. On failure the tail of OUT/stderr.log (interpreter log,
# sanitizer reports) is shown too.
cmake_minimum_required(VERSION 3.25)

foreach(v FUZZ MODE OUT)
  if(NOT DEFINED ${v})
    message(FATAL_ERROR "fuzz_regress.cmake: -D${v}=... is required")
  endif()
endforeach()

file(REMOVE_RECURSE "${OUT}")
file(MAKE_DIRECTORY "${OUT}")
if(MODE STREQUAL "replay")
  if(NOT DEFINED CASES)
    message(FATAL_ERROR "fuzz_regress.cmake: -DCASES=... is required for MODE=replay")
  endif()
  set(args --replay "${CASES}" --out "${OUT}" --jobs 3 --verbose)
elseif(MODE STREQUAL "smoke")
  foreach(v SEED PER_BATCH)
    if(NOT DEFINED ${v})
      message(FATAL_ERROR "fuzz_regress.cmake: -D${v}=... is required for MODE=smoke")
    endif()
  endforeach()
  set(args --seed ${SEED} --batches 1 --per-batch ${PER_BATCH} --out "${OUT}" --jobs 3)
else()
  message(FATAL_ERROR "fuzz_regress.cmake: unknown MODE '${MODE}'")
endif()

execute_process(COMMAND "${FUZZ}" ${args}
  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
message(STATUS "${out}")
if(NOT rc EQUAL 0 OR NOT out MATCHES "FUZZ_OK")
  set(log "")
  if(EXISTS "${OUT}/stderr.log")
    file(READ "${OUT}/stderr.log" log)
    string(LENGTH "${log}" n)
    if(n GREATER 6000)
      math(EXPR start "${n} - 6000")
      string(SUBSTRING "${log}" ${start} 6000 log)
    endif()
  endif()
  message(FATAL_ERROR "recomp_fuzz ${MODE} failed (exit ${rc})\n--- stdout ---\n${out}\n--- report ---\n${err}\n--- tail of ${OUT}/stderr.log ---\n${log}")
endif()
