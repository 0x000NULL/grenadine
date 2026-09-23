# End-to-end acceptance for STATUS.md M2.4 (host: fileio): ps2sdk's libcglue/regress sample runs its
# 14 newlib stdio self-checks (fopen/fgets/fread/fwrite/fseek/stat/mkdir/rmdir/opendir/readdir/
# rewinddir/open) against a copy of tests/elf/bin/samples/host through the FILEIO RPC HLE
# (ps2/iop/fileio.h), and every one must pass.
#
#   cmake -DRECOMP=<recomp exe> -DROOT=<checkout> -DMODE=notranslate|default -DOUT=<dir>
#         -P tests/e2e/regress.cmake
#
# MODE=notranslate `recomp build --no-translate` (100% interpreter); the one make check runs.
# MODE=default     `recomp build --rounds 2` (translated), for hand runs.
#
# regress never exits: after its summary it loops `sleep(10); printf("I am alive\n")`. So
#  * `recomp build`'s stage-6 profile run hits its 120 s cap and writes no trace, and the build
#    exits 1 after linking (DECISIONS.md #20, "a frame budget for such programs is M2.5/M2.6").
#    That exact failure is accepted here when the binary exists; any other build failure is not.
#  * the game runs with `--frames 700` (11.7 s of guest time: the tests, then one sleep(10)).
# No expected file is frozen (M2.6 freezes sample outputs after review); the checks below are the
# sample's own verdicts plus what the tests leave in the host directory.
cmake_minimum_required(VERSION 3.25)

foreach(v RECOMP ROOT MODE OUT)
  if(NOT DEFINED ${v})
    message(FATAL_ERROR "regress.cmake: -D${v}=... is required")
  endif()
endforeach()
if(NOT MODE STREQUAL "default" AND NOT MODE STREQUAL "notranslate")
  message(FATAL_ERROR "regress.cmake: MODE must be default or notranslate, got '${MODE}'")
endif()

set(elf "${ROOT}/tests/elf/bin/samples/regress.elf")
set(out "${OUT}/${MODE}")
set(binary "${out}/regress/x86_64-linux/regress")
set(host "${out}/host")
set(stdout_file "${out}/regress.stdout")
set(stderr_file "${out}/regress.stderr")
file(REMOVE "${binary}" "${stdout_file}" "${stderr_file}")
file(REMOVE_RECURSE "${host}")
file(MAKE_DIRECTORY "${out}")
# The tests write into the host directory (testfiles/dummy2, dummydir/): never the checkout's.
file(COPY "${ROOT}/tests/elf/bin/samples/host/" DESTINATION "${host}")

set(extra_args --no-package)
if(MODE STREQUAL "notranslate")
  list(APPEND extra_args --rounds 1 --no-translate)
else()
  list(APPEND extra_args --rounds 2)
endif()

# 1. recomp build
execute_process(
  COMMAND "${RECOMP}" build "${elf}" --platform ps2 --target x86_64-linux --out "${out}" ${extra_args}
  RESULT_VARIABLE build_rc
  OUTPUT_VARIABLE build_out
  ERROR_VARIABLE build_err)
if(NOT EXISTS "${binary}")
  message(FATAL_ERROR "recomp build regress (${MODE}) produced no ${binary} (exit ${build_rc})\n--- stdout ---\n${build_out}\n--- stderr ---\n${build_err}")
endif()
if(NOT build_rc EQUAL 0)
  string(FIND "${build_err}" "(exit 124) wrote no readable trace" _capped)
  if(_capped EQUAL -1)
    message(FATAL_ERROR "recomp build regress (${MODE}) failed with ${build_rc} for a reason other than the profile run's time cap\n--- stdout ---\n${build_out}\n--- stderr ---\n${build_err}")
  endif()
  message(STATUS "recomp build regress (${MODE}): profile run capped at 120 s (never-ending sample, DECISIONS.md #20); binary linked")
endif()

# 2. run it against the copied host directory.
set(run_args --headless --frames 700 --host-dir "${host}")
if(MODE STREQUAL "notranslate")
  list(APPEND run_args --no-translate)
endif()
execute_process(
  COMMAND "${binary}" ${run_args}
  RESULT_VARIABLE run_rc
  OUTPUT_FILE "${stdout_file}"
  ERROR_FILE "${stderr_file}"
  TIMEOUT 300)
file(READ "${stdout_file}" run_out)
file(READ "${stderr_file}" run_err)
if(NOT run_rc EQUAL 0)
  message(FATAL_ERROR "${binary} (${MODE}) exited ${run_rc}\n--- stdout ---\n${run_out}\n--- stderr ---\n${run_err}")
endif()

# 3. the sample's own verdicts: 14 tests, 14 "all checks passed", no FAILURE, the summary line,
#    and the sleep(10) loop reached once.
set(problems "")
foreach(want "Running 14 tests\n" "\nSUCCESS: all tests passed!\n" "\nI am alive\n"
             "entry[0] = dummy\nentry[1] = dummy2\nentry[0] = dummy\nentry[1] = dummy2\n")
  string(FIND "${run_out}" "${want}" _pos)
  if(_pos EQUAL -1)
    string(APPEND problems "stdout lacks: ${want}\n")
  endif()
endforeach()
string(FIND "${run_out}" "FAILURE" _pos)
if(NOT _pos EQUAL -1)
  string(APPEND problems "stdout contains FAILURE\n")
endif()
string(REGEX MATCHALL "SUCCESS: all checks passed" _passes "${run_out}")
list(LENGTH _passes n_pass)
if(NOT n_pass EQUAL 14)
  string(APPEND problems "${n_pass} tests printed 'SUCCESS: all checks passed' (want 14)\n")
endif()

# 4. the host directory afterwards: fwrite's file stays, create/remove's and mkdir/rmdir's do not.
if(EXISTS "${host}/testfiles/dummy2")
  file(READ "${host}/testfiles/dummy2" dummy2)
else()
  set(dummy2 "<missing>")
endif()
if(NOT dummy2 STREQUAL "hehello world")
  string(APPEND problems "host/testfiles/dummy2 is '${dummy2}' (want 'hehello world')\n")
endif()
if(EXISTS "${host}/dummydir")
  string(APPEND problems "host/dummydir still exists (rmdir did not remove it)\n")
endif()
file(READ "${host}/testfiles/dummy" dummy)
if(NOT dummy STREQUAL "hello world\n")
  string(APPEND problems "host/testfiles/dummy changed\n")
endif()

if(problems)
  message(FATAL_ERROR "regress (${MODE}):\n${problems}--- stdout ---\n${run_out}\n--- stderr ---\n${run_err}")
endif()
message(STATUS "e2e regress (${MODE}): 14/14 self-checks passed\n--- game stdout ---\n${run_out}")
