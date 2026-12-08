#!/usr/bin/env bash
# Build the context-layer smoke test (milestone 1).
#   scripts/build_ctx_smoke.sh x86     -> build/smoke_ctx        (native clang 21)
#   scripts/build_ctx_smoke.sh arm64   -> build/smoke_ctx_arm64  (cross, static, for Firefly board glibc 2.27)
set -euo pipefail
cd "$(dirname "$0")/.."

TC="$HOME/opt/gcc-arm-9.2-2019.12-x86_64-aarch64-none-linux-gnu"
MODE="${1:-x86}"
mkdir -p build

if [ "$MODE" = "x86" ]; then
    clang -std=c11 -O2 -Wall -Wextra -Isrc/cogo -o build/smoke_ctx \
        tests/smoke_context.c src/cogo/context.c \
        src/cogo/asm/make_x86_64_sysv_elf_gas.S \
        src/cogo/asm/jump_x86_64_sysv_elf_gas.S
    echo "built: build/smoke_ctx"
elif [ "$MODE" = "arm64" ]; then
    clang --target=aarch64-none-linux-gnu \
        --sysroot="$TC/aarch64-none-linux-gnu/libc" \
        --gcc-install-dir="$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1" \
        -static -std=c11 -O2 -Wall -Isrc/cogo -o build/smoke_ctx_arm64 \
        tests/smoke_context.c src/cogo/context.c \
        src/cogo/asm/make_arm64_aapcs_elf_gas.S \
        src/cogo/asm/jump_arm64_aapcs_elf_gas.S
    echo "built: build/smoke_ctx_arm64"
else
    echo "usage: $0 [x86|arm64]" >&2
    exit 1
fi
