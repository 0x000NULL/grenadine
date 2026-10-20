# Memory card end to end (STATUS.md M4.3, DECISIONS #58; ps2/iop/memcard.h): the own program
# mctest (tests/elf/ee/mctest.c: libmc through XMCSERV) and, in interp mode, mctestold (the same
# source through the old MCSERV protocol), in one mode per test:
#
#   cmake -DRECOMP=<recomp exe> -DROOT=<checkout> -DMODE=interp|translated -DOUT=<dir>
#         -P tests/e2e/memcard.cmake
#
# 1. The samples runner (src/verify/samples.h) builds them (translated: the profile loop,
#    --rounds 2, whose profile runs get a fresh card folder per round) and runs each twice with
#    --deterministic --hash-out on a fresh, empty card folder per run: identical hash.json (whose
#    item 9 is the card tree), exit 0, stdout == .expected (write, list, read back byte-exact,
#    seek, delete, attributes, error codes, the mc0: fileio device).
# 2. Persistence: the built mctest runs twice on one card folder under OUT; run 1 prints
#    mctest.expected (no previous save), run 2 mctest_run2.expected (it reads run 1's save back
#    byte-exact before it formats the card and writes it again).
# 3. On the host side, the card folder then holds exactly mc0/RECOMP-MCTEST/icon.sys and
#    save.dat, byte for byte what the program wrote (sha256 of the pattern it fills and of its
#    mcIcon, derived independently from the source with Python).
# Nothing is written outside OUT.
cmake_minimum_required(VERSION 3.25)

foreach(v RECOMP ROOT MODE OUT)
  if(NOT DEFINED ${v})
    message(FATAL_ERROR "memcard.cmake: -D${v}=... is required")
  endif()
endforeach()
if(NOT MODE STREQUAL "interp" AND NOT MODE STREQUAL "translated")
  message(FATAL_ERROR "memcard.cmake: MODE must be interp or translated, got '${MODE}'")
endif()

get_filename_component(OUT "${OUT}" ABSOLUTE)
get_filename_component(ROOT "${ROOT}" ABSOLUTE)
set(src "${ROOT}/tests/elf/bin/samples")
set(base "${OUT}/${MODE}")
set(dir "${base}/in")
set(work "${base}/work")
file(REMOVE_RECURSE "${base}")
file(MAKE_DIRECTORY "${dir}")
set(programs mctest)
if(MODE STREQUAL "interp")
  list(APPEND programs mctestold)
endif()
list(LENGTH programs n_programs)
foreach(p ${programs})
  foreach(ext elf run expected)
    file(COPY "${src}/${p}.${ext}" DESTINATION "${dir}")
  endforeach()
endforeach()

# 1. Fresh card per run, both runs identical, stdout == expected.
execute_process(
  COMMAND "${RECOMP}" verify --samples "${dir}" --mode ${MODE} --out "${work}" --runs 2 --jobs 3 --rounds 2 --timeout 600
  RESULT_VARIABLE rc
  OUTPUT_VARIABLE table
  ERROR_VARIABLE progress)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "recomp verify --samples (${MODE}) exited ${rc}\n--- stdout ---\n${table}\n--- stderr ---\n${progress}")
endif()
string(FIND "${table}" "samples: ${MODE} ${n_programs}/${n_programs}" _pos)
if(_pos EQUAL -1)
  set(got "")
  file(GLOB_RECURSE _outs "${work}/*/run1/stdout")
  foreach(o ${_outs})
    file(READ "${o}" _t)
    string(APPEND got "--- ${o} ---\n${_t}")
  endforeach()
  message(FATAL_ERROR "memory card samples (${MODE}) failed\n--- table ---\n${table}\n--- stderr ---\n${progress}\n${got}")
endif()

# 2. Two runs of the built mctest on one card folder.
set(bin "${work}/${MODE}/mctest/build/x86_64-linux/mctest")
if(NOT EXISTS "${bin}")
  message(FATAL_ERROR "memcard.cmake: no built binary at ${bin}")
endif()
set(card "${base}/card")
set(host "${base}/host")
file(MAKE_DIRECTORY "${host}")
set(args --deterministic --frames 600 --mc-dir "${card}" --host-dir "${host}")
if(MODE STREQUAL "interp")
  list(APPEND args --no-translate)
endif()
foreach(run 1 2)
  if(run EQUAL 1)
    set(want_file "${src}/mctest.expected")
  else()
    set(want_file "${src}/mctest_run2.expected")
  endif()
  execute_process(COMMAND "${bin}" ${args}
    RESULT_VARIABLE run_rc OUTPUT_VARIABLE got ERROR_VARIABLE err TIMEOUT 600)
  if(NOT run_rc EQUAL 0)
    message(FATAL_ERROR "mctest (${MODE}) run ${run} on ${card} exited ${run_rc}\n--- stdout ---\n${got}\n--- stderr ---\n${err}")
  endif()
  file(READ "${want_file}" want)
  if(NOT got STREQUAL want)
    file(WRITE "${base}/run${run}.stdout" "${got}")
    message(FATAL_ERROR "mctest (${MODE}) run ${run} on one card: stdout differs from ${want_file} "
                        "(got ${base}/run${run}.stdout)\n--- got ---\n${got}\n--- stderr ---\n${err}")
  endif()
endforeach()

# 3. The card folder on the host: exactly the save, byte for byte.
file(GLOB_RECURSE entries LIST_DIRECTORIES true RELATIVE "${card}" "${card}/*")
list(SORT entries)
set(want_entries "mc0;mc0/RECOMP-MCTEST;mc0/RECOMP-MCTEST/icon.sys;mc0/RECOMP-MCTEST/save.dat")
if(NOT entries STREQUAL want_entries)
  message(FATAL_ERROR "card folder ${card} holds '${entries}', expected '${want_entries}'")
endif()
set(want_save 5456172ec85b9a8ae250eb177483eb921115de37966968f0bdd2f1eb4c7477a9)  # 5000 bytes ((i*7+3)^(i>>8))&0xFF
set(want_icon ee6dd05646f3aeafa54818f1486692e13f8e70538a0f3bd286671bb77e6f80c7)  # mctest.c's mcIcon, 964 bytes
file(SIZE "${card}/mc0/RECOMP-MCTEST/save.dat" save_size)
file(SHA256 "${card}/mc0/RECOMP-MCTEST/save.dat" save_sha)
file(SIZE "${card}/mc0/RECOMP-MCTEST/icon.sys" icon_size)
file(SHA256 "${card}/mc0/RECOMP-MCTEST/icon.sys" icon_sha)
if(NOT save_size EQUAL 5000 OR NOT save_sha STREQUAL want_save)
  message(FATAL_ERROR "save.dat on the host: ${save_size} bytes, sha256 ${save_sha}; expected 5000 bytes, ${want_save}")
endif()
if(NOT icon_size EQUAL 964 OR NOT icon_sha STREQUAL want_icon)
  message(FATAL_ERROR "icon.sys on the host: ${icon_size} bytes, sha256 ${icon_sha}; expected 964 bytes, ${want_icon}")
endif()
message(STATUS "e2e memcard (${MODE}): ${programs} stdout == expected on a fresh card, deterministic; "
               "mctest run 2 read run 1's save back; host card holds save.dat ${save_sha} and icon.sys ${icon_sha}\n${table}")
