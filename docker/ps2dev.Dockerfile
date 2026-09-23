# ps2dev cross toolchain (ee-gcc, iop-gcc, dvp-as, ps2sdk) plus GNU make, which the upstream
# image does not ship. Only used by `make elf` to rebuild the committed test ELFs.
FROM ps2dev/ps2dev:latest
RUN apk add --no-cache make
WORKDIR /work
