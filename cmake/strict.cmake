# Per-target warning/codegen policy. Never set global flags: third_party code is compiled with
# -w and must not see -Werror.
#
# Floating point: guest float ops go through ps2float, which depends on the host NOT fusing
# (FMA), NOT reassociating, and NOT assuming a fixed rounding mode. Baseline x86-64 SSE2 for the
# host tool; generated game code adds -msse4.1 in game.cmake.
function(recomp_strict tgt)
  target_compile_options(${tgt} PRIVATE
    -Wall -Wextra -Werror -Wshadow -Wundef -Wcast-align
    -Wno-unused-function
    -ffp-contract=off -frounding-math -fno-fast-math
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
  )
  target_compile_definitions(${tgt} PRIVATE $<$<CONFIG:Debug>:RECOMP_CHECK=1>)
endfunction()
