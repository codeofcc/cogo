#!/usr/bin/env bash
# Build the cogo core (context + scheduler) and its smoke tests.
#   scripts/build.sh x86        -> build/smoke_ctx, build/smoke_sched, build/stress_cancel (native clang 21)
#   scripts/build.sh arm64      -> cross, static, for the Firefly board (glibc 2.27)
#   scripts/build.sh x86 bench  -> also build build/bench_switch
set -euo pipefail
cd "$(dirname "$0")/.."

TC="$HOME/opt/gcc-arm-9.2-2019.12-x86_64-aarch64-none-linux-gnu"
MODE="${1:-x86}"
BENCH="${2:-}"
mkdir -p build

CORE_SRC="src/cogo/context.c src/cogo/scheduler.c src/cogo/sync.c"

if [ "$MODE" = "x86" ]; then
    CC=clang
    COMMON=(-std=c11 -O2 -Wall -Wextra -pthread -Iinclude -Isrc/cogo
            src/cogo/asm/make_x86_64_sysv_elf_gas.S
            src/cogo/asm/jump_x86_64_sysv_elf_gas.S)
    $CC "${COMMON[@]}" -o build/smoke_ctx tests/smoke_context.c $CORE_SRC
    echo "built: build/smoke_ctx"
    $CC "${COMMON[@]}" -o build/smoke_sched tests/smoke_sched.c $CORE_SRC
    echo "built: build/smoke_sched"
    $CC "${COMMON[@]}" -o build/stress_cancel tests/stress_cancel.c $CORE_SRC
    echo "built: build/stress_cancel"
    $CC "${COMMON[@]}" -o build/smoke_sync tests/smoke_sync.c $CORE_SRC
    echo "built: build/smoke_sync"
    $CC "${COMMON[@]}" -o build/smoke_chan tests/smoke_chan.c $CORE_SRC src/cogo/chan.c
    echo "built: build/smoke_chan"
    $CC "${COMMON[@]}" -o build/smoke_spsc tests/smoke_spsc.c $CORE_SRC src/cogo/chan.c src/cogo/spsc.c
    echo "built: build/smoke_spsc"
    $CC "${COMMON[@]}" -o build/smoke_timer tests/smoke_timer.c $CORE_SRC src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c
    echo "built: build/smoke_timer"
    $CC "${COMMON[@]}" -o build/smoke_netio tests/smoke_netio.c $CORE_SRC src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c src/cogo/netio.c
    echo "built: build/smoke_netio"
    $CC "${COMMON[@]}" -o build/diag_gdb tests/diag_gdb.c $CORE_SRC
    $CC "${COMMON[@]}" -o build/diag_noyield tests/diag_noyield.c $CORE_SRC
    echo "built: diag_gdb + diag_noyield (W>=4; gdb/ptrace-free sync diagnostics)"
    if [ "$BENCH" = "bench" ]; then
        $CC "${COMMON[@]}" -o build/bench_switch tests/bench_switch.c $CORE_SRC
        echo "built: build/bench_switch"
    fi
elif [ "$MODE" = "arm64" ]; then
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -pthread -Iinclude -Isrc/cogo \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S \
        -o build/smoke_ctx_arm64 tests/smoke_context.c $CORE_SRC
    echo "built: build/smoke_ctx_arm64"
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -pthread -Iinclude -Isrc/cogo \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S \
        -o build/smoke_sched_arm64 tests/smoke_sched.c $CORE_SRC
    echo "built: build/smoke_sched_arm64"
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -pthread -Iinclude -Isrc/cogo \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S \
        -o build/stress_cancel_arm64 tests/stress_cancel.c $CORE_SRC
    echo "built: build/stress_cancel_arm64"
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -pthread -Iinclude -Isrc/cogo \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S \
        -o build/bench_switch_arm64 tests/bench_switch.c $CORE_SRC
    echo "built: build/bench_switch_arm64"
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -pthread -Iinclude -Isrc/cogo \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S \
        -o build/smoke_sync_arm64 tests/smoke_sync.c $CORE_SRC
    echo "built: build/smoke_sync_arm64"
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -pthread -Iinclude -Isrc/cogo \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S \
        -o build/smoke_chan_arm64 tests/smoke_chan.c $CORE_SRC src/cogo/chan.c
    echo "built: build/smoke_chan_arm64"
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -pthread -Iinclude -Isrc/cogo \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S \
        -o build/smoke_spsc_arm64 tests/smoke_spsc.c $CORE_SRC src/cogo/chan.c src/cogo/spsc.c
    echo "built: build/smoke_spsc_arm64"
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -pthread -Iinclude -Isrc/cogo \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S \
        -o build/smoke_timer_arm64 tests/smoke_timer.c $CORE_SRC src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c
    echo "built: build/smoke_timer_arm64"
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -pthread -Iinclude -Isrc/cogo \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S \
        -o build/smoke_netio_arm64 tests/smoke_netio.c $CORE_SRC src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c src/cogo/netio.c
    echo "built: build/smoke_netio_arm64"
else
    echo "usage: $0 [x86|arm64] [bench]" >&2
    exit 1
fi
