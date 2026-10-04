# ps2dev cross toolchain (ee-gcc, iop-gcc, dvp-as, ps2sdk) plus GNU make, which the upstream
# image does not ship. Only used by `make elf` to rebuild the committed test ELFs.
FROM ps2dev/ps2dev:latest@sha256:79c24d3762f5cfeee0beabeacc94480fe580d379d3e48a0bfbac681a8895daf6
RUN apk add --no-cache make
WORKDIR /work
