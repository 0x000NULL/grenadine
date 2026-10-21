# Audio end to end (STATUS.md M4.2, DECISIONS #57; ps2/iop/audio.h): the own program audtone
# (tests/elf/ee/audtone.c: 68 s of guest time through audsrv, 48000 Hz stereo, 22050 Hz mono, then
# 4 s of 48000 Hz stereo at audsrv_set_volume(50))
# and ps2sdk's audsrv samples playwav / playwav2 (host:song_22k.wav, 4 s), in the interpreter and
# translated:
#
#   cmake -DRECOMP=<recomp exe> -DROOT=<checkout> -DOUT=<dir> [-DPYTHON=python3] -P tests/e2e/audio.cmake
#
# The samples runner (src/verify/samples.h) builds each program in both modes (translated: the
# profile loop, --rounds 2) and runs it twice per mode with --deterministic --hash-out and, from
# the specs' `audio = wav`, --audio-wav runN/audio.wav; it requires identical hash.json (whose
# item 8 is the audio output and its underrun count), exit 0 and stdout == .expected. Then, per
# program, this script requires of the 4 WAV files (tools/wav-stats.py):
#   * the same sha256 in every run of both modes (the dump is a function of the guest and the
#     virtual clock only);
#   * non-silent: RMS above 0.05 of full scale (the programs play at half scale: ~0.35);
#   * "underruns 0" on every run's stderr ("recomp: audio: ...");
#   * audtone: at least 60 s of output (the M4.2 gate's 60 s without an underrun);
# and, on the (identical) dump, that it is the right audio (tools/wav-check.py, DECISIONS #64):
#   * playwav / playwav2: exactly the zero-order-hold upsample to 48000 Hz of song_22k.wav from
#     byte 0x30 on (both samples fseek there and stream the rest as 22050 Hz 16-bit stereo), no
#     frame different; audsrv_quit may drop at most one ring (10 feeds = 9400 bytes = 2350 frames);
#   * audtone: its last 4 s (after audsrv_set_volume(50): libaudsrv sends vol_values[12] = 0x0BC2,
#     the IOP's MAX_VOLUME is 0x3FFF) are its first 4 s scaled by 0x0BC2 / 0x3FFF, sample for
#     sample within 1 LSB.
cmake_minimum_required(VERSION 3.25)

foreach(v RECOMP ROOT OUT)
  if(NOT DEFINED ${v})
    message(FATAL_ERROR "audio.cmake: -D${v}=... is required")
  endif()
endforeach()
if(NOT DEFINED PYTHON)
  set(PYTHON python3)
endif()

set(src "${ROOT}/tests/elf/bin/samples")
set(dir "${OUT}/in")
set(work "${OUT}/work")
set(programs audtone playwav playwav2)
file(REMOVE_RECURSE "${OUT}")
file(MAKE_DIRECTORY "${dir}")
foreach(p ${programs})
  foreach(ext elf run expected)
    file(COPY "${src}/${p}.${ext}" DESTINATION "${dir}")
  endforeach()
endforeach()
file(COPY "${src}/host-audio" DESTINATION "${dir}")

execute_process(
  COMMAND "${RECOMP}" verify --samples "${dir}" --mode both --out "${work}" --runs 2 --jobs 3 --rounds 2 --timeout 900
  RESULT_VARIABLE rc
  OUTPUT_VARIABLE table
  ERROR_VARIABLE progress)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "recomp verify --samples exited ${rc}\n--- stdout ---\n${table}\n--- stderr ---\n${progress}")
endif()
string(FIND "${table}" "samples: interp 3/3 translated 3/3" _pos)
if(_pos EQUAL -1)
  message(FATAL_ERROR "audio samples failed\n--- table ---\n${table}\n--- stderr ---\n${progress}")
endif()

set(report "")
foreach(p ${programs})
  set(want_sha "")
  foreach(mode interp translated)
    foreach(run 1 2)
      set(rd "${work}/${mode}/${p}/runs/run${run}")
      set(wav "${rd}/audio.wav")
      if(NOT EXISTS "${wav}")
        message(FATAL_ERROR "${p} (${mode} run ${run}) wrote no ${wav}")
      endif()
      execute_process(COMMAND "${PYTHON}" -I "${ROOT}/tools/wav-stats.py" "${wav}"
        RESULT_VARIABLE src_rc OUTPUT_VARIABLE stats ERROR_VARIABLE stats_err)
      if(NOT src_rc EQUAL 0)
        message(FATAL_ERROR "tools/wav-stats.py ${wav} failed (${src_rc}): ${stats_err}")
      endif()
      string(REGEX MATCH "sha256 ([0-9a-f]+)" _m "${stats}")
      set(sha "${CMAKE_MATCH_1}")
      string(REGEX MATCH "rms ([0-9.]+)" _m "${stats}")
      set(rms "${CMAKE_MATCH_1}")
      string(REGEX MATCH "seconds ([0-9.]+)" _m "${stats}")
      set(seconds "${CMAKE_MATCH_1}")
      if(want_sha STREQUAL "")
        set(want_sha "${sha}")
      elseif(NOT sha STREQUAL want_sha)
        message(FATAL_ERROR "${p}: ${mode} run ${run} audio.wav sha256 ${sha} differs from interp run 1's ${want_sha}")
      endif()
      if(rms LESS 0.05)
        message(FATAL_ERROR "${p} (${mode} run ${run}): audio.wav is (nearly) silent: rms ${rms}\n${stats}")
      endif()
      if(p STREQUAL "audtone" AND seconds LESS 60)
        message(FATAL_ERROR "audtone (${mode} run ${run}): only ${seconds} s of audio, the gate needs 60 s")
      endif()
      file(READ "${rd}/stdout.err" err)
      string(REGEX MATCH "recomp: audio: [^\n]*" audio_line "${err}")
      if(NOT audio_line MATCHES ", underruns 0(,|$)")
        message(FATAL_ERROR "${p} (${mode} run ${run}): expected 'underruns 0', got '${audio_line}'")
      endif()
    endforeach()
  endforeach()
  set(wav "${work}/interp/${p}/runs/run1/audio.wav")
  if(p STREQUAL "audtone")
    set(check volume "${wav}" --seconds 4 --num 0x0BC2 --den 0x3FFF)
  else()
    set(check zoh "${src}/host-audio/song_22k.wav" "${wav}" --offset 0x30 --rate 22050 --channels 2 --max-lost 2350)
  endif()
  execute_process(COMMAND "${PYTHON}" -I "${ROOT}/tools/wav-check.py" ${check}
    RESULT_VARIABLE chk_rc OUTPUT_VARIABLE chk_out ERROR_VARIABLE chk_err)
  string(STRIP "${chk_out}" chk_out)
  if(NOT chk_rc EQUAL 0)
    message(FATAL_ERROR "${p}: audio content check failed (${chk_rc}): ${chk_out}${chk_err}")
  endif()
  string(APPEND report "  ${p}: ${seconds} s, rms ${rms}, underruns 0, sha256 ${want_sha} (interp = translated, 2 runs each)\n    ${chk_out}\n")
endforeach()
message(STATUS "e2e audio: every WAV non-silent, identical across runs and modes, no underrun, content as derived\n${report}${table}")
