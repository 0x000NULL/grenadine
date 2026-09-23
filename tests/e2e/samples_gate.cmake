# Samples floor (STATUS.md M2.6): runs the ps2sdk samples runner in interp mode over
# tests/elf/bin/samples (every <name>.elf with a <name>.run spec, src/verify/samples.h): each
# sample is built, run 3 times with --deterministic --hash-out (the hash files must be identical)
# and, where <name>.expected exists, its stdout compared byte for byte. Fails when fewer samples
# pass than the committed floor.
#
#   cmake -DRECOMP=<recomp exe> -DDIR=<tests/elf/bin/samples> -DFLOOR=<FLOOR file> -DOUT=<dir>
#         -P tests/e2e/samples_gate.cmake
#
# The floor file holds one integer. Raising it locks progress in; lowering it needs a
# DECISIONS.md entry (CONTRIBUTING.md rule 3). A count above the floor passes and says so.
cmake_minimum_required(VERSION 3.25)

foreach(v RECOMP DIR FLOOR OUT)
  if(NOT DEFINED ${v})
    message(FATAL_ERROR "samples_gate.cmake: -D${v}=... is required")
  endif()
endforeach()

file(READ "${FLOOR}" floor_text)
string(STRIP "${floor_text}" floor)
if(NOT floor MATCHES "^[0-9]+$")
  message(FATAL_ERROR "${FLOOR} must hold a single non-negative integer, got '${floor}'")
endif()

file(REMOVE_RECURSE "${OUT}")
file(MAKE_DIRECTORY "${OUT}")
execute_process(
  COMMAND "${RECOMP}" verify --samples "${DIR}" --mode interp --out "${OUT}" --runs 3 --jobs 3 --timeout 600
  RESULT_VARIABLE rc
  OUTPUT_VARIABLE table
  ERROR_VARIABLE progress)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "recomp verify --samples exited ${rc}\n--- stdout ---\n${table}\n--- stderr ---\n${progress}")
endif()

string(REGEX MATCH "samples: interp ([0-9]+)/([0-9]+)" _m "${table}")
if(NOT _m)
  message(FATAL_ERROR "no 'samples: interp P/N' summary line in the runner output:\n${table}\n--- stderr ---\n${progress}")
endif()
set(passed "${CMAKE_MATCH_1}")
set(total "${CMAKE_MATCH_2}")

message(STATUS "--- runner table ---\n${table}")
if(passed LESS floor)
  message(FATAL_ERROR "samples_gate: interp ${passed}/${total} is below the floor ${floor} (${FLOOR})\n--- stderr ---\n${progress}")
endif()
if(passed GREATER floor)
  message(STATUS "samples_gate: interp ${passed}/${total} is above the floor ${floor}: raise ${FLOOR} to lock it in")
endif()
message(STATUS "samples_gate: interp ${passed}/${total} (floor ${floor})")
