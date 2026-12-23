#!/usr/bin/env bash
# cogo 单元测试一键复测 —— 用法：
#   bash scripts/test_unit.sh              # 五套件 ASan+UBSan（改功能后必跑）
#   bash scripts/test_unit.sh --tsan       # TSan（动了并发/OS 线程路径后必跑）
#   bash scripts/test_unit.sh --trace      # +unit_trace 六套件，-DCOGO_TEST_TRACE=1 白盒探针
#   bash scripts/test_unit.sh --filter X   # 只跑名字含 X 的 case
#   bash scripts/test_unit.sh --tsan --filter sync
# 判定：每套件尾行 ## TEST RESULT: cases=N failed=0；五套件合计 60 cases / 705 checks。
set -u
cd "$(dirname "$0")/.."

MODE="asan"; FILTER=""
while [ $# -gt 0 ]; do
  case "$1" in
    --tsan) MODE="tsan" ;;
    --trace) MODE="trace" ;;
    --filter) shift; FILTER="${1:-}" ;;
    *) echo "unknown arg: $1" >&2; exit 2 ;;
  esac
  shift
done

SUITE="sched chan sync timer netio boundary"
if [ "$MODE" = "trace" ]; then SUITE="$SUITE trace"; fi
SRC="src/cogo/context.c src/cogo/scheduler.c src/cogo/sync.c src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c src/cogo/netio.c src/cogo/fs_uring_linux.c"
OUT="/tmp/cogo-unit-$$"; mkdir -p "$OUT"

if [ "$MODE" = "tsan" ]; then
  FLAGS="-std=c11 -O1 -g -fsanitize=thread"
  EXTRA=""
elif [ "$MODE" = "trace" ]; then
  FLAGS="-std=c11 -O1 -g -Wall -Wextra -DCOGO_TEST_TRACE=1"
  EXTRA="ASAN_OPTIONS=detect_leaks=0"
else
  FLAGS="-std=c11 -O1 -g -Wall -Wextra -fsanitize=address,undefined"
  EXTRA="ASAN_OPTIONS=detect_leaks=0"
fi

pass=0; fail=0; total_cases=0; total_checks=0
for t in $SUITE; do
  exe="$OUT/u_$t"
  # shellcheck disable=SC2086
  clang $FLAGS -Iinclude -Isrc -Isrc/cogo -Itests/testlib \
    -o "$exe" tests/unit/unit_$t.c tests/testlib/test_main.c $SRC \
    src/cogo/asm/make_x86_64_sysv_elf_gas.S src/cogo/asm/jump_x86_64_sysv_elf_gas.S \
    -lpthread -ldl || { echo "BUILD FAIL: unit_$t"; fail=$((fail+1)); continue; }
  # shellcheck disable=SC2086
  out=$(env $EXTRA "$exe" ${FILTER:+--filter "$FILTER"} 2>&1); rc=$?
  line=$(printf '%s\n' "$out" | grep '## TEST RESULT' | tail -1)
  [ -z "$line" ] && line="(no result line, rc=$rc)"
  echo "unit_$t: $line"
  if printf '%s' "$line" | grep -q 'failed=0'; then
    pass=$((pass+1))
    c=$(printf '%s' "$line" | sed -n 's/.*cases=\([0-9]*\).*/\1/p')
    k=$(printf '%s' "$line" | sed -n 's/.*checks=\([0-9]*\).*/\1/p')
    total_cases=$((total_cases+c)); total_checks=$((total_checks+k))
  else
    fail=$((fail+1)); printf '%s\n' "$out" | grep -m 5 -B 2 'FAIL'
  fi
done

echo "----"
echo "SUITE: $pass passed, $fail failed; cases=$total_cases checks=$total_checks (filter=${FILTER:-none}, mode=$MODE)"
rm -rf "$OUT"
[ "$fail" -eq 0 ]
