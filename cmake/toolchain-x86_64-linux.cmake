# Native Linux x86_64 target. Exists so `recomp build --target x86_64-linux` and the Windows
# target go through the same code path in stage 5 (link): one toolchain file per target triple.
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(CMAKE_C_COMPILER   gcc)
set(CMAKE_CXX_COMPILER g++)
