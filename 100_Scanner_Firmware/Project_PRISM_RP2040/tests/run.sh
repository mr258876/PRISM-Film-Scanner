#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Linux host regression tests. Requires GCC with ASan/UBSan, timeout and Pico
# SDK 2.2 pioasm on PATH. Run tests/run.sh or set PIOASM=/path/to/pioasm.
# RP_SRC optionally selects a different absolute firmware source directory.
set -euo pipefail
cd "$(dirname "$0")"
src=${RP_SRC:-..}
pioasm=${PIOASM:-pioasm}
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

# Forward SDK includes to the host doubles. Assemble the actual PIO source
# to use its current pin initialization and program sizes in every run.
for h in hardware/{clocks,dma,gpio,irq,pio,sync,pwm,flash,regs/{io_bank0,pio},structs/{io_bank0,pio}} pico/{flash,multicore,stdlib,time}; do
    mkdir -p "$out/${h%/*}"
    printf '#include "sdk.h"\n' > "$out/$h.h"
done
"$pioasm" -o c-sdk "$src/prism.pio" "$out/prism.pio.h"

sources=("$src"/{adc_control,runtime_params,persistent_params,AD9826_SPI/AD9826_SPI}.c)
gcc -std=gnu11 -I . -I "$out" -iquote "$src" \
    -Wall -Wextra -Werror -Wno-unused-parameter \
    -O1 -g -fsanitize=address,undefined -fno-pie -no-pie \
    harness.c "${sources[@]}" -o "$out/test"

# Each boot gets fresh C globals, as on the board.
export UBSAN_OPTIONS=halt_on_error=1
timeout 10 "$out/test"
timeout 10 "$out/test" --boot-powered
timeout 10 "$out/test" --v1
