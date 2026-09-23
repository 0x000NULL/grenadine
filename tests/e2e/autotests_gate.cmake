# Conformance floor for the interpreter (STATUS.md M1.3): runs the ps2autotests runner in interp
# mode over the conformance set and fails when fewer tests pass than the committed floor.
#
#   cmake -DRECOMP=<recomp exe> -DDIR=<tests/elf/bin/autotests> -DFLOOR=<INTERP_FLOOR file>
#         -DOUT=<dir> -P tests/e2e/autotests_gate.cmake
#
# The floor file holds one integer. Raising it locks progress in; lowering it needs a
# DECISIONS.md entry (CONTRIBUTING.md rule 3). A count above the floor passes and says so, so the floor
# can be raised in the same change that earned it.
cmake_minimum_required(VERSION 3.25)

foreach(v RECOMP DIR FLOOR OUT)
  if(NOT DEFINED ${v})
    message(FATAL_ERROR "autotests_gate.cmake: -D${v}=... is required")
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
  COMMAND "${RECOMP}" verify --autotests "${DIR}" --mode interp --out "${OUT}" --jobs 3 --timeout 60
  RESULT_VARIABLE rc
  OUTPUT_VARIABLE table
  ERROR_VARIABLE progress)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "recomp verify --autotests exited ${rc}\n--- stdout ---\n${table}\n--- stderr ---\n${progress}")
endif()

string(REGEX MATCH "autotests: interp ([0-9]+)/([0-9]+)" _m "${table}")
if(NOT _m)
  message(FATAL_ERROR "no 'autotests: interp P/N' summary line in the runner output:\n${table}\n--- stderr ---\n${progress}")
endif()
set(passed "${CMAKE_MATCH_1}")
set(total "${CMAKE_MATCH_2}")

message(STATUS "--- runner table ---\n${table}")
if(passed LESS floor)
  message(FATAL_ERROR "autotests_interp_gate: interp ${passed}/${total} is below the floor ${floor} (${FLOOR})\n--- stderr ---\n${progress}")
endif()
if(passed GREATER floor)
  message(STATUS "autotests_interp_gate: interp ${passed}/${total} is above the floor ${floor}: raise ${FLOOR} to lock it in")
endif()
message(STATUS "autotests_interp_gate: interp ${passed}/${total} (floor ${floor})")
