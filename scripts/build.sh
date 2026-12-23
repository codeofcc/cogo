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
    $CC "${COMMON[@]}" -o build/smoke_ctx tests/smoke_context.c $CORE_SRC src/cogo/timer.c
    echo "built: build/smoke_ctx"
    $CC "${COMMON[@]}" -o build/smoke_sched tests/smoke_sched.c $CORE_SRC src/cogo/timer.c
    echo "built: build/smoke_sched"
    $CC "${COMMON[@]}" -o build/smoke_sched_here tests/smoke_sched_here.c $CORE_SRC src/cogo/timer.c
    echo "built: build/smoke_sched_here"
    $CC "${COMMON[@]}" -o build/stress_cancel tests/stress_cancel.c $CORE_SRC src/cogo/timer.c
    echo "built: build/stress_cancel"
    $CC "${COMMON[@]}" -o build/smoke_sync tests/smoke_sync.c $CORE_SRC src/cogo/timer.c
    echo "built: build/smoke_sync"
    $CC "${COMMON[@]}" -o build/smoke_chan tests/smoke_chan.c $CORE_SRC src/cogo/chan.c src/cogo/timer.c
    echo "built: build/smoke_chan"
    $CC "${COMMON[@]}" -o build/smoke_spsc tests/smoke_spsc.c $CORE_SRC src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c
    echo "built: build/smoke_spsc"
    $CC "${COMMON[@]}" -o build/smoke_timer tests/smoke_timer.c $CORE_SRC src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c
    echo "built: build/smoke_timer"
    $CC "${COMMON[@]}" -o build/smoke_netio tests/smoke_netio.c $CORE_SRC src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c src/cogo/netio.c src/cogo/fs_uring_linux.c
    echo "built: build/smoke_netio"
    $CC "${COMMON[@]}" -o build/smoke_fs_hook tests/smoke_fs_hook.c $CORE_SRC src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c src/cogo/netio.c src/cogo/fs_uring_linux.c
    echo "built: build/smoke_fs_hook"
    $CC "${COMMON[@]}" -o build/bench_fs_hook tests/bench_fs_hook.c $CORE_SRC src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c src/cogo/netio.c src/cogo/fs_uring_linux.c
    echo "built: build/bench_fs_hook"
    $CC "${COMMON[@]}" -o build/diag_gdb tests/diag_gdb.c $CORE_SRC src/cogo/timer.c
    $CC "${COMMON[@]}" -o build/diag_noyield tests/diag_noyield.c $CORE_SRC src/cogo/timer.c
    echo "built: diag_gdb + diag_noyield (W>=4; gdb/ptrace-free sync diagnostics)"
    if [ "$BENCH" = "bench" ]; then
        $CC "${COMMON[@]}" -o build/bench_switch tests/bench_switch.c $CORE_SRC src/cogo/timer.c
        echo "built: build/bench_switch"
    fi
elif [ "$MODE" = "arm64" ]; then
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -D_GNU_SOURCE -pthread -Iinclude -Isrc/cogo \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S \
        -o build/smoke_ctx_arm64 tests/smoke_context.c $CORE_SRC src/cogo/timer.c
    echo "built: build/smoke_ctx_arm64"
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -D_GNU_SOURCE -pthread -Iinclude -Isrc/cogo \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S \
        -o build/smoke_sched_arm64 tests/smoke_sched.c $CORE_SRC src/cogo/timer.c
    echo "built: build/smoke_sched_arm64"
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -D_GNU_SOURCE -pthread -Iinclude -Isrc/cogo \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S \
        -o build/smoke_sched_here_arm64 tests/smoke_sched_here.c $CORE_SRC src/cogo/timer.c
    echo "built: build/smoke_sched_here_arm64"
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -D_GNU_SOURCE -pthread -Iinclude -Isrc/cogo \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S \
        -o build/stress_cancel_arm64 tests/stress_cancel.c $CORE_SRC src/cogo/timer.c
    echo "built: build/stress_cancel_arm64"
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -D_GNU_SOURCE -pthread -Iinclude -Isrc/cogo \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S \
        -o build/bench_switch_arm64 tests/bench_switch.c $CORE_SRC src/cogo/timer.c
    echo "built: build/bench_switch_arm64"
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -D_GNU_SOURCE -pthread -Iinclude -Isrc/cogo \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S \
        -o build/smoke_sync_arm64 tests/smoke_sync.c $CORE_SRC src/cogo/timer.c
    echo "built: build/smoke_sync_arm64"
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -D_GNU_SOURCE -pthread -Iinclude -Isrc/cogo \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S \
        -o build/smoke_chan_arm64 tests/smoke_chan.c $CORE_SRC src/cogo/chan.c src/cogo/timer.c
    echo "built: build/smoke_chan_arm64"
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -D_GNU_SOURCE -pthread -Iinclude -Isrc/cogo \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S \
        -o build/smoke_spsc_arm64 tests/smoke_spsc.c $CORE_SRC src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c
    echo "built: build/smoke_spsc_arm64"
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -D_GNU_SOURCE -pthread -Iinclude -Isrc/cogo \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S \
        -o build/smoke_timer_arm64 tests/smoke_timer.c $CORE_SRC src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c
    echo "built: build/smoke_timer_arm64"
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -D_GNU_SOURCE -pthread -Iinclude -Isrc/cogo \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S \
        -o build/smoke_netio_arm64 tests/smoke_netio.c $CORE_SRC src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c src/cogo/netio.c src/cogo/fs_uring_linux.c
    echo "built: build/smoke_netio_arm64"
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -D_GNU_SOURCE -pthread -Iinclude -Isrc/cogo \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S \
        -o build/smoke_fs_hook_arm64 tests/smoke_fs_hook.c $CORE_SRC src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c src/cogo/netio.c src/cogo/fs_uring_linux.c
    echo "built: build/smoke_fs_hook_arm64"
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -D_GNU_SOURCE -pthread -Iinclude -Isrc/cogo \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S \
        -o build/bench_fs_hook_arm64 tests/bench_fs_hook.c $CORE_SRC src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c src/cogo/netio.c src/cogo/fs_uring_linux.c
    echo "built: build/bench_fs_hook_arm64"

elif [ "$MODE" = "windows-arm64" ]; then
    # Windows context backend = fcontext PE asm (m9), cross-compiled with
    # zig cc (mingw-w64 crt, zero install). The former Win32 Fiber backend
    # is gone (thread-bound resume + global FIFO = scheduler-fiber
    # double-run DEP crash); fcontext is migration-safe, so multi-worker
    # runs here like on POSIX. m13: netio ships on Windows too - the IOCP
    # completion backend (netio_win.c) replaces the epoll readiness
    # reactor; hook install(STATIC) is unsupported there (no preload).
    # -lwinmm: the scheduler requests 1 ms timer resolution
    # (timeBeginPeriod) so cond-timeout deadlines are not late by a
    # 15.6 ms system tick. -lws2_32: winsock for the netio layer.
    # Canonical target is aarch64 (the 0.12 test box is ARM64-native).
    # x64 also builds natively now: the x86_64 PE asm pair is vendored
    # and a real x64 Windows box is reachable over a reverse SSH tunnel.
    ZIG=${ZIG:-$HOME/projects/mediaserver-eval/zig-get/zig/zig}
    WIN_ASM="src/cogo/asm/make_arm64_aapcs_pe_armclang.S src/cogo/asm/jump_arm64_aapcs_pe_armclang.S"
    WIN_CORE="src/cogo/context.c src/cogo/scheduler.c src/cogo/sync.c src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c src/cogo/netio_win.c src/cogo/fs_iocp_win.c src/cogo/win_iocp_internal.c"
    WIN_LIBS="-lwinmm -lws2_32 -lpsapi"
    for t in smoke_context smoke_sched smoke_sched_here smoke_sync smoke_chan smoke_spsc smoke_timer; do
        $ZIG cc -target aarch64-windows-gnu -std=c11 -O2 -Wall \
            -Iinclude -Isrc -Isrc/cogo \
            -o "build/${t}_win_arm64.exe" "tests/$t.c" $WIN_CORE $WIN_ASM $WIN_LIBS
        echo "built: build/${t}_win_arm64.exe"
    done
    $ZIG cc -target aarch64-windows-gnu -std=c11 -O2 -Wall \
        -Iinclude -Isrc -Isrc/cogo \
        -o build/smoke_netio_win_arm64.exe tests/smoke_netio.c $WIN_CORE $WIN_ASM $WIN_LIBS
    echo "built: build/smoke_netio_win_arm64.exe"

elif [ "$MODE" = "windows-x64" ]; then
    # x64 Windows = x86_64 PE asm pair (clang/GAS syntax, .def/.seh_* COFF
    # metadata, same vendor pass as the arm64 armclang pair). Everything
    # else - zig cc mingw-w64 crt, -lwinmm, suite set - is identical to
    # windows-arm64, including the m13 IOCP netio backend. Intended
    # target: a real x64 Windows box over SSH.
    ZIG=${ZIG:-$HOME/projects/mediaserver-eval/zig-get/zig/zig}
    WIN_ASM="src/cogo/asm/make_x86_64_ms_pe_clang_gas.S src/cogo/asm/jump_x86_64_ms_pe_clang_gas.S"
    WIN_CORE="src/cogo/context.c src/cogo/scheduler.c src/cogo/sync.c src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c src/cogo/netio_win.c src/cogo/fs_iocp_win.c src/cogo/win_iocp_internal.c"
    WIN_LIBS="-lwinmm -lws2_32 -lpsapi"
    for t in smoke_context smoke_sched smoke_sched_here smoke_sync smoke_chan smoke_spsc smoke_timer; do
        $ZIG cc -target x86_64-windows-gnu -std=c11 -O2 -Wall \
            -Iinclude -Isrc -Isrc/cogo \
            -o "build/${t}_win_x64.exe" "tests/$t.c" $WIN_CORE $WIN_ASM $WIN_LIBS
        echo "built: build/${t}_win_x64.exe"
    done
    $ZIG cc -target x86_64-windows-gnu -std=c11 -O2 -Wall \
        -Iinclude -Isrc -Isrc/cogo \
        -o build/smoke_netio_win_x64.exe tests/smoke_netio.c $WIN_CORE $WIN_ASM $WIN_LIBS
    echo "built: build/smoke_netio_win_x64.exe"

elif [ "$MODE" = "android-arm64" ] || [ "$MODE" = "android-x64" ]; then
    # Bionic (NDK). Compiles all seven suites; there is no Android device
    # on this network, so this is build-verification only (API 24+).
    NDK=${NDK:-$HOME/Android/Sdk/ndk/28.2.13676358}
    TC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin
    INC="-Iinclude -Isrc -Isrc/cogo"
    if [ "$MODE" = "android-arm64" ]; then
        CCX=$TC/aarch64-linux-android24-clang
        ASM="src/cogo/asm/make_arm64_aapcs_elf_gas.S src/cogo/asm/jump_arm64_aapcs_elf_gas.S"
        SUF=android_arm64
    else
        CCX=$TC/x86_64-linux-android24-clang
        ASM="src/cogo/asm/make_x86_64_sysv_elf_gas.S src/cogo/asm/jump_x86_64_sysv_elf_gas.S"
        SUF=android_x64
    fi
    for t in smoke_context smoke_sched smoke_sched_here smoke_sync smoke_chan smoke_spsc smoke_timer smoke_netio; do
        $CCX -std=c11 -O2 -Wall $INC -o "build/${t}_${SUF}" "tests/$t.c" \
            $CORE_SRC src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c src/cogo/netio.c $ASM
        echo "built: build/${t}_${SUF}"
    done

elif [ "$MODE" = "asm-check" ]; then
    # Vendor-asm regression gate: assemble every vendored make/jump pair
    # to an object with clang's integrated assembler for its target. No
    # execution (only x86_64 and arm64 have runnable targets here) - this
    # catches accidental edits to the vendored asm, not semantics.
    FAIL=0
    T=""; X=""
    acheck() { # target extra-flags file
        if clang --target="$1" $2 -c "$3" -o /tmp/cogo_asm_check.o 2>/tmp/cogo_asm_err.log; then
            echo "ok   $3 ($1)"
        else
            echo "FAIL $3 ($1)"; head -3 /tmp/cogo_asm_err.log; FAIL=1
        fi
    }
    for f in make_x86_64_sysv_elf_gas.S jump_x86_64_sysv_elf_gas.S \
             make_arm64_aapcs_elf_gas.S jump_arm64_aapcs_elf_gas.S \
             make_i386_sysv_elf_gas.S jump_i386_sysv_elf_gas.S \
             make_loongarch64_sysv_elf_gas.S jump_loongarch64_sysv_elf_gas.S \
             make_ppc32_sysv_elf_gas.S jump_ppc32_sysv_elf_gas.S \
             make_ppc64_sysv_elf_gas.S jump_ppc64_sysv_elf_gas.S; do
        case $f in
            *x86_64*) T=x86_64-linux-gnu; X="";;
            *arm64*)  T=aarch64-linux-gnu; X="";;
            *i386*)   T=i386-linux-gnu; X="";;
            *loongarch64*) T=loongarch64-linux-gnu; X="";;
            *ppc32*)  T=powerpc-linux-gnu; X="";;
            *ppc64*)  T=powerpc64le-linux-gnu; X="";;
        esac
        acheck "$T" "$X" "src/cogo/asm/$f"
    done
    acheck arm-linux-gnueabihf "-march=armv7-a" src/cogo/asm/make_arm_aapcs_elf_gas.S
    acheck arm-linux-gnueabihf "-march=armv7-a" src/cogo/asm/jump_arm_aapcs_elf_gas.S
    acheck riscv64-linux-gnu "-march=rv64gc" src/cogo/asm/make_riscv64_sysv_elf_gas.S
    acheck riscv64-linux-gnu "-march=rv64gc" src/cogo/asm/jump_riscv64_sysv_elf_gas.S
    acheck aarch64-apple-macos11 "" src/cogo/asm/make_arm64_aapcs_macho_gas.S
    acheck aarch64-apple-macos11 "" src/cogo/asm/jump_arm64_aapcs_macho_gas.S
    acheck x86_64-apple-macos10.12 "" src/cogo/asm/make_x86_64_sysv_macho_gas.S
    acheck x86_64-apple-macos10.12 "" src/cogo/asm/jump_x86_64_sysv_macho_gas.S
    # Windows PE pairs (clang's integrated assembler accepts the GNU-family
    # armclang syntax; .def/.seh_* and .drectve included).
    acheck aarch64-windows-gnu "" src/cogo/asm/make_arm64_aapcs_pe_armclang.S
    acheck aarch64-windows-gnu "" src/cogo/asm/jump_arm64_aapcs_pe_armclang.S
    acheck x86_64-windows-gnu "" src/cogo/asm/make_x86_64_ms_pe_clang_gas.S
    acheck x86_64-windows-gnu "" src/cogo/asm/jump_x86_64_ms_pe_clang_gas.S
    [ $FAIL = 0 ] && echo "ASM CHECK ALL OK" || exit 1

else
    echo "usage: $0 [x86|arm64|windows-arm64|windows-x64|android-arm64|android-x64|asm-check] [bench]" >&2
    exit 1
fi