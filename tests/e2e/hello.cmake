# End-to-end acceptance for hello.elf (CONTRIBUTING.md rule 5): `recomp build` must
# turn tests/elf/bin/hello.elf into a native x86_64-linux binary whose stdout is byte-for-byte
# tests/elf/bin/hello.expected, in every pipeline mode.
#
#   cmake -DRECOMP=<recomp exe> -DROOT=<checkout> -DMODE=default|notranslate|loop -DOUT=<dir>
#         -P tests/e2e/hello.cmake
#
# MODE=default     every liftable function is translated; the trace must show translated cycles.
# MODE=notranslate `recomp build --no-translate`: nothing is lifted, the binary is 100%
#                  interpreter and the trace must show zero translated cycles.
# MODE=loop        the profile loop (`--rounds 5 --expect ...`) must reach a fixed point in
#                  round 2 (round 1 finds the two function-pointer targets static discovery
#                  cannot see), report coverage >= 99.9%, pass --expect, and package the game
#                  under --dist.
# Any failure is a FATAL_ERROR carrying the captured output, so ctest --output-on-failure shows it.
cmake_minimum_required(VERSION 3.25)

foreach(v RECOMP ROOT MODE OUT)
  if(NOT DEFINED ${v})
    message(FATAL_ERROR "hello.cmake: -D${v}=... is required")
  endif()
endforeach()
if(NOT MODE STREQUAL "default" AND NOT MODE STREQUAL "notranslate" AND NOT MODE STREQUAL "loop")
  message(FATAL_ERROR "hello.cmake: MODE must be default, notranslate or loop, got '${MODE}'")
endif()

set(elf "${ROOT}/tests/elf/bin/hello.elf")
set(expected "${ROOT}/tests/elf/bin/hello.expected")
set(out "${OUT}/${MODE}")
set(trace "${out}/trace.json")
set(stdout_file "${out}/hello.stdout")
set(stderr_file "${out}/hello.stderr")
set(binary "${out}/hello/x86_64-linux/hello")
set(build_json "${out}/hello/build.json")
set(dist "${out}/dist")

# Every mode packages under its own --dist so the checkout's dist/ is never touched by ctest.
set(extra_args --dist "${dist}")
if(MODE STREQUAL "notranslate")
  list(APPEND extra_args --no-translate)
elseif(MODE STREQUAL "loop")
  list(APPEND extra_args --rounds 5 --expect "${expected}")
endif()

# A stale trace/stdout from an earlier run must never satisfy the checks below. The loop mode
# also drops the prior inventory: seeded with a converged one, round 1 would already be the
# fixed point and the rounds_run assertion would be meaningless.
file(REMOVE "${trace}" "${stdout_file}" "${stderr_file}" "${binary}" "${build_json}")
if(MODE STREQUAL "loop")
  file(REMOVE "${out}/hello/inventory.json")
endif()
file(MAKE_DIRECTORY "${out}")

# 1. recomp build
execute_process(
  COMMAND "${RECOMP}" build "${elf}" --platform ps2 --target x86_64-linux --out "${out}" ${extra_args}
  RESULT_VARIABLE build_rc
  OUTPUT_VARIABLE build_out
  ERROR_VARIABLE build_err)
if(NOT build_rc EQUAL 0)
  message(FATAL_ERROR "recomp build (${MODE}) failed with ${build_rc}\n--- stdout ---\n${build_out}\n--- stderr ---\n${build_err}")
endif()
if(NOT EXISTS "${binary}")
  message(FATAL_ERROR "recomp build (${MODE}) exited 0 but ${binary} does not exist\n--- stdout ---\n${build_out}\n--- stderr ---\n${build_err}")
endif()
foreach(artifact "${out}/hello/inventory.json" "${build_json}" "${out}/hello/CMakeLists.txt" "${out}/hello/trace.json")
  if(NOT EXISTS "${artifact}")
    message(FATAL_ERROR "recomp build (${MODE}) did not write ${artifact}")
  endif()
endforeach()

# 2. run the game headless; stdout goes to a file so the comparison is byte-exact.
execute_process(
  COMMAND "${binary}" --headless --trace "${trace}"
  RESULT_VARIABLE run_rc
  OUTPUT_FILE "${stdout_file}"
  ERROR_FILE "${stderr_file}"
  TIMEOUT 120)
file(READ "${stdout_file}" run_out)
file(READ "${stderr_file}" run_err)
if(NOT run_rc EQUAL 0)
  message(FATAL_ERROR "${binary} (${MODE}) exited ${run_rc}\n--- stdout ---\n${run_out}\n--- stderr ---\n${run_err}")
endif()

# 3. stdout == hello.expected, byte for byte.
execute_process(
  COMMAND "${CMAKE_COMMAND}" -E compare_files "${stdout_file}" "${expected}"
  RESULT_VARIABLE cmp_rc
  OUTPUT_QUIET ERROR_QUIET)
if(NOT cmp_rc EQUAL 0)
  file(READ "${expected}" want)
  message(FATAL_ERROR "${binary} (${MODE}) stdout differs from hello.expected\n--- got ---\n${run_out}\n--- want ---\n${want}\n--- stderr ---\n${run_err}")
endif()

# 4. trace.json: cycles_translated must be 0 in notranslate mode and > 0 otherwise.
if(NOT EXISTS "${trace}")
  message(FATAL_ERROR "${binary} (${MODE}) did not write ${trace}\n--- stderr ---\n${run_err}")
endif()
file(READ "${trace}" trace_text)
string(REGEX MATCH "\"cycles_translated\":[ ]*([0-9]+)" _m "${trace_text}")
if(NOT _m)
  message(FATAL_ERROR "${trace} (${MODE}) has no cycles_translated field:\n${trace_text}")
endif()
set(cycles_translated "${CMAKE_MATCH_1}")
string(REGEX MATCH "\"cycles_total\":[ ]*([0-9]+)" _m "${trace_text}")
if(NOT _m)
  message(FATAL_ERROR "${trace} (${MODE}) has no cycles_total field:\n${trace_text}")
endif()
set(cycles_total "${CMAKE_MATCH_1}")

if(MODE STREQUAL "notranslate")
  if(NOT cycles_translated EQUAL 0)
    message(FATAL_ERROR "--no-translate build reported cycles_translated=${cycles_translated} (want 0):\n${trace_text}")
  endif()
else()
  if(NOT cycles_translated GREATER 0)
    message(FATAL_ERROR "${MODE} build reported cycles_translated=${cycles_translated} (want > 0):\n${trace_text}")
  endif()
endif()

# 5. loop mode: build.json must record a round-2 fixed point at >= 99.9% coverage with --expect
#    passed, and the packaged game must exist under --dist and print the same bytes.
if(MODE STREQUAL "loop")
  file(READ "${build_json}" bj)
  foreach(want "\"fixed_point\": true" "\"rounds_run\": 2" "\"pass\": true" "\"mode\": \"stdout\"")
    string(FIND "${bj}" "${want}" _pos)
    if(_pos EQUAL -1)
      message(FATAL_ERROR "build.json (loop) lacks ${want}:\n${bj}\n--- build stderr ---\n${build_err}")
    endif()
  endforeach()
  string(REGEX MATCH "\"coverage\":[ ]*([0-9.]+)" _m "${bj}")
  if(NOT _m)
    message(FATAL_ERROR "build.json (loop) has no numeric coverage:\n${bj}")
  endif()
  set(coverage "${CMAKE_MATCH_1}")
  if(coverage LESS 0.999)
    message(FATAL_ERROR "build.json (loop) coverage=${coverage} (want >= 0.999):\n${bj}\n--- build stderr ---\n${build_err}")
  endif()
  if(NOT cycles_translated EQUAL cycles_total)
    message(FATAL_ERROR "loop build still leaves cycles in the interpreter: cycles_translated=${cycles_translated} cycles_total=${cycles_total}:\n${trace_text}")
  endif()
  set(packaged "${dist}/x86_64-linux/hello/hello")
  foreach(f "${packaged}" "${dist}/x86_64-linux/hello/README.md" "${dist}/x86_64-linux/hello/data/.keep")
    if(NOT EXISTS "${f}")
      message(FATAL_ERROR "recomp build (loop) did not package ${f}\n--- stdout ---\n${build_out}")
    endif()
  endforeach()
  execute_process(
    COMMAND "${packaged}" --headless
    RESULT_VARIABLE pkg_rc
    OUTPUT_FILE "${out}/packaged.stdout"
    ERROR_QUIET
    TIMEOUT 120)
  if(NOT pkg_rc EQUAL 0)
    message(FATAL_ERROR "${packaged} exited ${pkg_rc}")
  endif()
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -E compare_files "${out}/packaged.stdout" "${expected}"
    RESULT_VARIABLE pkg_cmp
    OUTPUT_QUIET ERROR_QUIET)
  if(NOT pkg_cmp EQUAL 0)
    message(FATAL_ERROR "${packaged} stdout differs from hello.expected")
  endif()
  message(STATUS "e2e hello (loop): fixed point, coverage=${coverage}, packaged at ${dist}/x86_64-linux/hello")
  message(STATUS "--- recomp build stderr ---\n${build_err}")
endif()

message(STATUS "e2e hello (${MODE}): stdout matches hello.expected; cycles_total=${cycles_total} cycles_translated=${cycles_translated}")
message(STATUS "--- game stdout ---\n${run_out}")
