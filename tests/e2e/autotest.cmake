# End-to-end acceptance for one ps2autotests ELF (STATUS.md M1.2): `recomp build` turns the ELF
# into a native x86_64-linux binary; running it must exit 0 and print exactly the real-hardware
# .expected file (ps2sdk printf -> fileio RPC over SIF -> console sink).
#
#   cmake -DRECOMP=<recomp exe> -DELF=<test.elf> -DEXPECTED=<test.expected> -DMODE=default|notranslate
#         -DOUT=<dir> -P tests/e2e/autotest.cmake
#
# MODE=notranslate `recomp build --no-translate` (100% interpreter; a few seconds per ELF).
# MODE=default     every liftable function is translated. Roughly 5-6 minutes per autotest ELF at
#                  ninja -j3 (docs/autotests-baseline.md), so only notranslate runs in make check.
# The profile loop is limited to one round (--rounds 1): the loop's fixed point is M1.9's job.
cmake_minimum_required(VERSION 3.25)

foreach(v RECOMP ELF EXPECTED MODE OUT)
  if(NOT DEFINED ${v})
    message(FATAL_ERROR "autotest.cmake: -D${v}=... is required")
  endif()
endforeach()
if(NOT MODE STREQUAL "default" AND NOT MODE STREQUAL "notranslate")
  message(FATAL_ERROR "autotest.cmake: MODE must be default or notranslate, got '${MODE}'")
endif()

get_filename_component(title "${ELF}" NAME_WE)
set(out "${OUT}/${MODE}")
set(binary "${out}/${title}/x86_64-linux/${title}")
set(stdout_file "${out}/${title}.stdout")
set(stderr_file "${out}/${title}.stderr")
file(REMOVE "${binary}" "${stdout_file}" "${stderr_file}")
file(MAKE_DIRECTORY "${out}")

set(extra_args --rounds 1 --no-package)
if(MODE STREQUAL "notranslate")
  list(APPEND extra_args --no-translate)
endif()

# 1. recomp build
execute_process(
  COMMAND "${RECOMP}" build "${ELF}" --platform ps2 --target x86_64-linux --out "${out}" ${extra_args}
  RESULT_VARIABLE build_rc
  OUTPUT_VARIABLE build_out
  ERROR_VARIABLE build_err)
if(NOT build_rc EQUAL 0)
  message(FATAL_ERROR "recomp build ${title} (${MODE}) failed with ${build_rc}\n--- stdout ---\n${build_out}\n--- stderr ---\n${build_err}")
endif()
if(NOT EXISTS "${binary}")
  message(FATAL_ERROR "recomp build ${title} (${MODE}) exited 0 but ${binary} does not exist\n--- stdout ---\n${build_out}")
endif()

# 2. run it headless; stdout to a file so the comparison is byte-exact.
execute_process(
  COMMAND "${binary}" --headless
  RESULT_VARIABLE run_rc
  OUTPUT_FILE "${stdout_file}"
  ERROR_FILE "${stderr_file}"
  TIMEOUT 300)
file(READ "${stdout_file}" run_out)
file(READ "${stderr_file}" run_err)
if(NOT run_rc EQUAL 0)
  message(FATAL_ERROR "${binary} (${MODE}) exited ${run_rc}\n--- stdout ---\n${run_out}\n--- stderr ---\n${run_err}")
endif()

# 3. stdout == .expected, byte for byte.
execute_process(
  COMMAND "${CMAKE_COMMAND}" -E compare_files "${stdout_file}" "${EXPECTED}"
  RESULT_VARIABLE cmp_rc
  OUTPUT_QUIET ERROR_QUIET)
if(NOT cmp_rc EQUAL 0)
  file(READ "${EXPECTED}" want)
  message(FATAL_ERROR "${binary} (${MODE}) stdout differs from ${EXPECTED}\n--- got ---\n${run_out}\n--- want ---\n${want}\n--- stderr ---\n${run_err}")
endif()

message(STATUS "e2e autotest ${title} (${MODE}): stdout matches ${EXPECTED}")
message(STATUS "--- game stderr (HLE backlog) ---\n${run_err}")
