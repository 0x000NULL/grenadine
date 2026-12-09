# Oracle image (M3.2, pipeline stage 7c): Play! built from source as a libretro core, driven by
# retroarch under xvfb with Mesa llvmpipe. Play! boots bare ELFs with its own HLE BIOS; no Sony
# BIOS exists in this image or anywhere in the repo. Not part of `make check` (too heavy):
# `gmake oracle-image` builds it, `gmake oracle-smoke` proves it. See docs/oracle.md.
#
# Play! (https://github.com/jpd002/Play-) is BSD-2-Clause; the pinned commit is recorded in
# LICENSES.md and TARGETS.md (oracle row) and written into every run's meta.json.

# ------------------------------------------------------------------ build stage
FROM ubuntu:24.04@sha256:008173c23f95b170204355c12626cb5a965d779a7e1283b09e9cffbb1bf33ca3 AS build
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential cmake ninja-build git ca-certificates python3 \
        libgl-dev libglu1-mesa-dev libglew-dev libcurl4-openssl-dev libbz2-dev zlib1g-dev \
    && rm -rf /var/lib/apt/lists/*

# Pinned upstream commit (same commit the M1/M2 reference reads used). Submodules are fetched at
# the commits this tree records.
ARG PLAY_COMMIT=83700b2c31e593bc94e845b4b31b797be84dda59
RUN git init /src/Play- && cd /src/Play- \
    && git remote add origin https://github.com/jpd002/Play-.git \
    && git fetch --depth 1 origin ${PLAY_COMMIT} \
    && git checkout --detach FETCH_HEAD \
    && git submodule update --init --recursive \
    && git rev-parse HEAD > /src/PLAY_COMMIT \
    && git submodule status --recursive > /src/PLAY_SUBMODULES

# Four patches, each explained in the file itself and in docs/oracle.md. 1: present a frame at every
# VBLANK (FLIP_FLAG_FORCE) so retroarch frame F == Play!'s F-th VBLANK and idle programs keep
# producing frames. 2: with PLAY_DUMP_DIR set, dump every presented frame (oracle v2, one boot for
# all frames; inert when unset). 3: present at the CRT size the flip was queued with (PAL / 480p
# frames were drawn off-centre into the initial 640x448 window). 4: keep the 3-byte PSMCT24 grouping
# across IMAGE packets (gsKit's 0x7FFF-qword packets are not a multiple of 3 bytes). DECISIONS #35.
# Kept as .patch files so the pinned upstream tree stays verifiable.
COPY oracle/play-force-vblank-flip.patch oracle/play-dump-frames.patch oracle/play-crt-present.patch \
     oracle/play-ct24-packet-carry.patch /src/patches/
RUN cd /src/Play- && git apply -v /src/patches/play-force-vblank-flip.patch     && git apply -v /src/patches/play-dump-frames.patch \
    && git apply -v /src/patches/play-crt-present.patch \
    && git apply -v /src/patches/play-ct24-packet-carry.patch

# Build parallelism is capped (DECISIONS #9: 6-CPU / 16 GB VM shared by several agents).
ARG JOBS=3
RUN cmake -S /src/Play- -B /src/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DBUILD_LIBRETRO_CORE=ON -DBUILD_PLAY=OFF -DBUILD_TESTS=OFF -DBUILD_PSFPLAYER=OFF \
    && ninja -C /src/build -j${JOBS} play_libretro \
    && strip /src/build/Source/ui_libretro/play_libretro.so

# ---------------------------------------------------------------- runtime stage
FROM ubuntu:24.04@sha256:008173c23f95b170204355c12626cb5a965d779a7e1283b09e9cffbb1bf33ca3
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        retroarch xvfb xauth libgl1-mesa-dri libglx-mesa0 libopengl0 libglew2.2 libcurl4t64 \
        python3 ca-certificates \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /src/build/Source/ui_libretro/play_libretro.so /opt/play/play_libretro.so
COPY --from=build /src/PLAY_COMMIT /src/PLAY_SUBMODULES /opt/play/
COPY --from=build /src/Play-/License.txt /opt/play/License.txt
COPY --from=build /src/patches /opt/play/patches
# Force Mesa's software rasterizer: deterministic, no GPU needed.
ENV LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe
WORKDIR /work
