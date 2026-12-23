#!/usr/bin/env bash
# scripts/run_unit_tests.sh - one-shot unit regression for cogo.
#
# usage:
#   scripts/run_unit_tests.sh                # all 5 suites, ASan+UBSan
#   scripts/run_unit_tests.sh --tsan         # ThreadSanitizer pass
#   scripts/run_unit_tests.sh --plain        # O2, no sanitizer (fast)
#   scripts/run_unit_tests.sh --filter CASE  # single case, all suites
#   scripts/run_unit_tests.sh --cov          # coverage report (llvm-cov)
#
# exit 0 = all suites green. Each suite prints one machine-readable tail:
#   ## TEST RESULT: cases=N failed=K checks=M
set -u
cd "$(dirname "$0")/.."

SRC="src/cogo/context.c src/cogo/scheduler.c src/cogo/sync.c src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c src/cogo/netio.c src/cogo/fs_uring_linux.c"
ASM="src/cogo/asm/make_x86_64_sysv_elf_gas.S src/cogo/asm/jump_x86_64_sysv_elf_gas.S"
UNITS="sched chan sync timer netio"
MODE="asan"
FILTER=""
COV=0

while [ $# -gt 0 ]; do
    case "$1" in
        --tsan)  MODE="tsan" ;;
        --plain) MODE="plain" ;;
        --cov)   COV=1 ;;
        --filter) FILTER="$2"; shift ;;
        *) echo "unknown option: $1"; exit 2 ;;
    esac
    shift
done

case "$MODE" in
    tsan)  CFLAGS="-std=c11 -O1 -g -fsanitize=thread";        RUNENV="TSAN_OPTIONS=halt_on_error=0" ;;
    plain) CFLAGS="-std=c11 -O2 -g -Wall -Wextra";            RUNENV="" ;;
    *)     CFLAGS="-std=c11 -O1 -g -Wall -Wextra -fsanitize=address,undefined"; RUNENV="ASAN_OPTIONS=detect_leaks=0" ;;
esac
[ $COV = 1 ] && CFLAGS="$CFLAGS -DCOGO_ENABLE_LIBC_HOOK=0 -fprofile-instr-generate -fcoverage-mapping"

WORK="${TMPDIR:-/tmp}/cogo-unit-regression"
mkdir -p "$WORK"

fail=0
for t in $UNITS; do
    bin="$WORK/unit_$t"
    if ! clang $CFLAGS -Iinclude -Isrc -Isrc/cogo -Itests/testlib \
         -o "$bin" tests/unit/unit_$t.c tests/testlib/test_main.c \
         $SRC $ASM -lpthread -ldl 2> "$WORK/build_$t.log"; then
        echo "BUILD FAIL $t:"; head -5 "$WORK/build_$t.log"; fail=1; continue
    fi
    farg=""
    [ -n "$FILTER" ] && farg="--filter $FILTER"
    if [ $COV = 1 ]; then
        rm -f "$WORK/unit_$t.profraw"
        env LLVM_PROFILE_FILE="$WORK/unit_$t.profraw" $RUNENV "$bin" $farg > "$WORK/run_$t.log" 2>&1
    else
        env $RUNENV "$bin" $farg > "$WORK/run_$t.log" 2>&1
    fi
    rc=$?
    tail -1 "$WORK/run_$t.log" | sed "s/^/[$MODE] $t /"
    [ $rc -ne 0 ] && { grep -m3 FAIL "$WORK/run_$t.log"; fail=1; }
done

if [ $COV = 1 ]; then
    PDATA="llvm-profdata"; LCOV="llvm-cov"
    command -v llvm-profdata >/dev/null 2>&1 || {
        for d in /usr/lib/llvm-*/bin; do
            [ -x "$d/llvm-profdata" ] && PDATA="$d/llvm-profdata" && LCOV="$d/llvm-cov" && break
        done
    }
    PROFDATA="$WORK/all.profdata"
    "$PDATA" merge -o "$PROFDATA" "$WORK"/*.profraw || exit 1
    echo "---- coverage (row = library module, cols = lines/branches) ----"
    "$LCOV" report "$WORK/unit_sched" -instr-profile="$PROFDATA" \
        src/cogo/scheduler.c src/cogo/sync.c src/cogo/chan.c \
        src/cogo/spsc.c src/cogo/timer.c src/cogo/netio.c | tail -8
    echo "per-line drill-down: $LCOV show $WORK/unit_sched -instr-profile=$PROFDATA src/cogo/<mod>.c"
fi

exit $fail
