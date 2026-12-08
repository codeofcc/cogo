#!/usr/bin/env bash
# Build/verify the header contract. No pipes on compile steps: a compile
# failure must fail the script, not silently run a stale binary.
set -u -o pipefail
cd "$(dirname "$0")/.."

INC="-Iinclude"
STRICT="-Wall -Wextra -Wpedantic -Werror -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wold-style-definition"
FAIL=0
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

step() { printf '\n\033[1m== %s ==\033[0m\n' "$1"; }
ok()   { printf '  PASS  %s\n' "$1"; }
bad()  { printf '  FAIL  %s\n' "$1"; FAIL=$((FAIL+1)); }

CCS=(gcc clang)

# ---------------------------------------------------------------- 1. C compile
step "headers + abi_check compile as C (strict)"
for cc in "${CCS[@]}"; do
  command -v "$cc" >/dev/null || { echo "  skip  $cc (not installed)"; continue; }
  for std in c11 c17 gnu11 gnu17; do
    out=$($cc -std=$std $STRICT $INC -c tests/abi_check.c -o "$TMP/abi_${cc}_${std}.o" 2>&1)
    rc=$?
    if [ $rc -eq 0 ]; then ok "$cc -std=$std abi_check.c"
    else bad "$cc -std=$std abi_check.c"; echo "$out" | sed 's/^/        /'; fi
  done
done

# ------------------------------------------------- 2. each header is self-contained
step "each header compiles ALONE (no hidden include order dependence)"
for h in cogo/config.h cogo/cogo.h cogo/sync.h cogo/timer.h cogo/netio.h cogo_all.h; do
  for cc in "${CCS[@]}"; do
    command -v "$cc" >/dev/null || continue
    printf '#include <%s>\nint main(void){return 0;}\n' "$h" > "$TMP/hdr.c"
    out=$($cc -std=c11 $STRICT $INC -c "$TMP/hdr.c" -o "$TMP/hdr_${cc}.o" 2>&1); rc=$?
    if [ $rc -eq 0 ]; then ok "$cc  $h (alone)"
    else bad "$cc  $h (alone)"; echo "$out" | sed 's/^/        /' | head -20; fi
  done
done

# ------------------------------------------------- 3. C++ consumers
step "headers are consumable from C++ (vpc is C++; the FFI layer stays C ABI)"
for cc in "${CCS[@]}"; do
  command -v "$cc" >/dev/null || continue
  cxx="${cc/clang/clang}"; [ "$cc" = gcc ] && cxx=g++
  command -v "$cxx" >/dev/null || continue
  for std in c++17 c++20; do
    out=$($cxx -std=$std -Wall -Wextra -Werror $INC -fsyntax-only tests/consumer_cpp.cpp 2>&1); rc=$?
    if [ $rc -eq 0 ]; then ok "$cxx -std=$std consumer_cpp.cpp"
    else bad "$cxx -std=$std consumer_cpp.cpp"; echo "$out" | sed 's/^/        /' | head -30; fi
  done
done

# ------------------------------------------------- 4. opacity is enforced
step "opaque handles CANNOT be sizeof'd or dereferenced (negative tests)"
declare -A NEG=(
  [sizeof_cogo_chan]='sizeof(cogo_chan)'
  [sizeof_cogo_scheduler]='sizeof(cogo_scheduler)'
  [sizeof_cogo_deadline]='sizeof(cogo_deadline)'
  [sizeof_cogo_timer_set]='sizeof(cogo_timer_set)'
  [sizeof_cogo_pacer]='sizeof(cogo_pacer)'
  [sizeof_cogo_spsc]='sizeof(cogo_spsc)'
)
for name in "${!NEG[@]}"; do
  printf '#include <cogo_all.h>\nint main(void){ return (int)sizeof(%s); }\n' "${NEG[$name]}" > "$TMP/neg_$name.c"
  out=$(clang -std=c11 $INC -fsyntax-only "$TMP/neg_$name.c" 2>&1); rc=$?
  if [ $rc -ne 0 ] && echo "$out" | grep -qiE 'incomplete type|invalid application of .sizeof'; then
    ok "rejected: ${NEG[$name]} ($name)"
  else
    bad "should have been rejected: ${NEG[$name]} ($name)"
    echo "$out" | sed 's/^/        /' | head -8
  fi
done

# ------------------------------------------------- 5. run the abi check
step "abi_check runs and its claims hold at runtime"
BIN=""
for cc in "${CCS[@]}"; do
  # -f, not -x: a .o file is not executable, and testing it with -x silently
  # yields "no binary found" and skips the whole runtime check.
  [ -f "$TMP/abi_${cc}_c11.o" ] && { BIN="$TMP/abi_${cc}_c11.o"; break; }
done
if [ -n "$BIN" ]; then
  # link a stub cogo_version() so abi_check can run without the library:
  # the header contract is what is being tested here, not the implementation.
  printf 'int cogo_version(void){return 0x10000;}\n' > "$TMP/stub.c"
  if clang -std=c11 $INC "$TMP/stub.c" "$BIN" -o "$TMP/abi" 2>"$TMP/link.err"; then
    out=$("$TMP/abi"); rc=$?
    printf '%s\n' "$out" | sed 's/^/        /'
    if [ $rc -eq 0 ] && printf '%s\n' "$out" | grep -q 'ABI CHECK PASSED'; then
      ok "abi_check executed and self-verified"
    else
      bad "abi_check exited $rc without printing ABI CHECK PASSED"
    fi
  else
    bad "abi_check link"; cat "$TMP/link.err" | sed 's/^/        /'
  fi
else
  # A skipped runtime check must be a failure, never a silent pass.
  bad "no abi_check object found to run (runtime check was SKIPPED)"
fi

printf '\n\033[1m%s\033[0m\n' "$( [ $FAIL -eq 0 ] && echo 'ALL HEADER CONTRACT CHECKS PASSED' || echo "$FAIL CHECK(S) FAILED" )"
exit $FAIL
