# Scripted pad input end to end (STATUS.md M4.1, docs/pad-script.md): the own program padscript
# (tests/elf/ee/padscript.c) driven by tests/elf/bin/samples/padscript.pad must print exactly
# padscript.expected, in one mode per test:
#
#   cmake -DRECOMP=<recomp exe> -DROOT=<checkout> -DMODE=interp|translated -DOUT=<dir>
#         -P tests/e2e/pad_script.cmake
#
# It runs the samples runner (src/verify/samples.h) on a directory holding only padscript's
# .elf/.run/.pad/.expected: build (translated: the profile loop, --rounds 2, whose profile runs
# get the script too), 2 runs with --deterministic --hash-out --pad-script (identical hash.json),
# stdout == .expected byte for byte. samples_gate covers the interp mode again among all samples.
cmake_minimum_required(VERSION 3.25)

foreach(v RECOMP ROOT MODE OUT)
  if(NOT DEFINED ${v})
    message(FATAL_ERROR "pad_script.cmake: -D${v}=... is required")
  endif()
endforeach()
if(NOT MODE STREQUAL "interp" AND NOT MODE STREQUAL "translated")
  message(FATAL_ERROR "pad_script.cmake: MODE must be interp or translated, got '${MODE}'")
endif()

set(src "${ROOT}/tests/elf/bin/samples")
set(dir "${OUT}/${MODE}/in")
set(work "${OUT}/${MODE}/work")
file(REMOVE_RECURSE "${OUT}/${MODE}")
file(MAKE_DIRECTORY "${dir}")
foreach(ext elf run pad expected)
  file(COPY "${src}/padscript.${ext}" DESTINATION "${dir}")
endforeach()

execute_process(
  COMMAND "${RECOMP}" verify --samples "${dir}" --mode ${MODE} --out "${work}" --runs 2 --jobs 3 --rounds 2 --timeout 600
  RESULT_VARIABLE rc
  OUTPUT_VARIABLE table
  ERROR_VARIABLE progress)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "recomp verify --samples (${MODE}) exited ${rc}\n--- stdout ---\n${table}\n--- stderr ---\n${progress}")
endif()
string(FIND "${table}" "samples: ${MODE} 1/1" _pos)
if(_pos EQUAL -1)
  set(got "")
  file(GLOB_RECURSE _outs "${work}/*run1*stdout*")
  foreach(o ${_outs})
    file(READ "${o}" _t)
    string(APPEND got "--- ${o} ---\n${_t}")
  endforeach()
  message(FATAL_ERROR "padscript (${MODE}) failed\n--- table ---\n${table}\n--- stderr ---\n${progress}\n${got}")
endif()
message(STATUS "e2e pad script (${MODE}): padscript stdout == expected, deterministic\n${table}")
