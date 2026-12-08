# vendored fcontext assembly

Source: `~/projects/fvp/ffi/_deps/vpc/_deps/libgo/third_party/boost_context/src/asm/`
(Boost.Context by Oliver Kowalke, Boost Software License 1.0 — the license
header is preserved inside each .S file.)

Copied 2026-12-08. Only the subset cogo v0.1 compiles is vendored:
make+jump for x86_64 SysV ELF and arm64 AAPCS ELF. The `ontop_fcontext`
variants get vendored when a caller exists (not needed by the current
one-way exit design). Mach-O variants arrive with the macOS milestone.

Provenance of the choice: this exact asm (as part of the libgo fork) has
been cross-assembled and run green on the Firefly aarch64 board
(glibc 2.27, static), and the same ABI was verified on Windows ARM64
via Win32 Fiber (see mediaserver-eval/NOTES.md).
