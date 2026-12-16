#!/usr/bin/env bash
#
# mayhem/build.sh — build libusb_stm32's fuzz harnesses and the functional test.
#
# Upstream's Makefile only cross-compiles for ARM (arm-none-eabi-gcc + CMSIS fetched by `make cmsis`).
# The portable part of the stack, src/usbd_core.c, and the demo device demo/cdc_loop.c need neither:
# usb.h only needs one MCU macro to name the hardware driver (-DSTM32F429xx -> usbd_otgfs, which the
# harnesses provide as a mock), and stm32_compat.h's <stm32.h> is an empty stub (CMSIS is only used
# under CDC_USE_IRQ, which the demo leaves off). So everything builds for the host from the checkout,
# offline. The register-level drivers (src/usbd_stm32*.c/.S) are MMIO-only and not built.
set -euo pipefail
[ -n "${SOURCE_DATE_EPOCH:-}" ] || unset SOURCE_DATE_EPOCH

: "${SANITIZER_FLAGS=-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer}"
: "${DEBUG_FLAGS:=-g -gdwarf-3}"
: "${CC:=clang}" ; : "${LIB_FUZZING_ENGINE:=-fsanitize=fuzzer}"
: "${MAYHEM_JOBS:=$(nproc)}"
: "${COVERAGE_FLAGS=}"
: "${SRC:=/mayhem}"
: "${STANDALONE_FUZZ_MAIN:?STANDALONE_FUZZ_MAIN must point at the base image run-once driver}"

cd "$SRC"
B="$SRC/mayhem/build"          # gitignored (mayhem/.gitignore)
mkdir -p "$B"

CFLAGS_COMMON="-std=gnu11 -I$SRC/inc -I$SRC/mayhem/harnesses -I$SRC/mayhem/harnesses/stub -DSTM32F429xx"
FUZZ_CFLAGS="$CFLAGS_COMMON $SANITIZER_FLAGS $DEBUG_FLAGS -O1 -fsanitize=fuzzer-no-link"

# 1) The project (USB core) with the sanitizers + SanCov, and the LSan-off hook.
$CC $FUZZ_CFLAGS -c src/usbd_core.c -o "$B/usbd_core.o"
$CC $CFLAGS_COMMON $SANITIZER_FLAGS $DEBUG_FLAGS -c mayhem/lsan_off.c -o "$B/lsan_off.o"
$CC $CFLAGS_COMMON $SANITIZER_FLAGS $DEBUG_FLAGS -c "$STANDALONE_FUZZ_MAIN" -o "$B/standalone_main.o"

# 2) Harnesses: libFuzzer binary + run-once standalone reproducer each.
#    fuzz_cdc_loop compiles demo/cdc_loop.c into its own TU, so the demo is instrumented too.
for h in fuzz_usbd_core fuzz_cdc_loop; do
  $CC $FUZZ_CFLAGS -c "mayhem/harnesses/$h.c" -o "$B/$h.o"
  $CC $SANITIZER_FLAGS $DEBUG_FLAGS $LIB_FUZZING_ENGINE "$B/$h.o" "$B/usbd_core.o" "$B/lsan_off.o" -o "$B/$h"
  $CC $SANITIZER_FLAGS $DEBUG_FLAGS "$B/standalone_main.o" "$B/$h.o" "$B/usbd_core.o" "$B/lsan_off.o" -o "$B/$h-standalone"
done

# 3) Functional test (known-answer enumeration of the demo device), normal flags, no sanitizers.
$CC $CFLAGS_COMMON -O2 $COVERAGE_FLAGS mayhem/harnesses/test_usbd.c src/usbd_core.c -o "$B/test_usbd"

ls -l "$B"/fuzz_* "$B/test_usbd"
