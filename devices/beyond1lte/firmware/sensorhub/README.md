# Sensor hub firmware (BCM4775 B0)

`bcm_sensorhub_a1.bin` is the sensor-hub application (the GNSS chip's MCU) for the Galaxy S10 (beyond1lte,
Exynos 9820). `drivers/input/ssp/hakios.ssp9820.c` loads it through the chip's ROM at boot when `shub=4` or more.

Where it comes from: Samsung's GPL kernel for the S10
(`arch/arm64/boot/dts/samsung/exynos9820-beyond1lte_*` tree, `drivers/sensorhub/brcm/bbdpl/r_os/bbd_patch_file_beyond.h`,
the `bbd_patch_file_beyond.h` of the Android R release), not from the phone. The header is a text copy of the ROM patch:
its own trailer says

- `<BlobLength=438949>`
- `<AsicVersion=0x004775B0>` (BCM4775 B0, the same chip the S9 has)
- `<Name=bcm_sensorhub_a1>`
- `<PatchAddress=0x00800161>` (where the ROM jumps after the download)

It is turned into this binary by taking the hex digits of the header's `<Blob=...>` lines in order. The S10's firmware is
a different build from the S9's (`devices/starlte`'s is 410700 bytes); do not swap them.

`SHA256SUMS` is checked by `userland/build.sh` before the file goes into `fw/`, and the kernel checks the patch records
again as it writes them (`docs/gnss.md`, step 4).
