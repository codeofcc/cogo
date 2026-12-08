# TSan fiber-API experiments (2026-12-08, llvm-21, x86_64)

Why: fcontext bare jumps confuse TSan's fast-unwind (bp=0 -> StackDepot SEGV /
"nested bug"). Fix direction = TSan fiber API (__tsan_create_fiber /
switch_to_fiber / get_current_fiber), like boost.context / sanitizer two-phase
switch (D54889). Run with: clang -std=c11 -O1 -g -fsanitize=thread <file>
src/cogo/asm/{make,jump}_x86_64_sysv_elf_gas.S

| file | shape | result |
|---|---|---|
| diag_uc.c | ucontext, canon pattern, main thread only | PASS |
| diag_fc.c | fcontext, canon pattern, main thread only | PASS |
| diag_fc2.c | fcontext + pthread worker, malloc stack, 100 rounds, malloc in coroutine | PASS |
| diag_fc3.c | fc2 + pthread mutex around switches | PASS |
| diag_fc4.c | fc3 + 4 workers + 8 task fibers migrating | **DEADLYSIGNAL (TSan runtime itself)** |
| diag_fc5.c | fc4 pinned per-worker (no migration) | (harness bug, hung - not a runtime datapoint) |

Conclusions:
1. TSan fiber API works with fcontext as long as a fiber stays on one OS
   thread; worker = implicit fiber (get_current_fiber), task = create_fiber.
2. llvm-21 TSan SEGVs when a created fiber migrates between OS threads.
   Not a cogo bug - diag_fc4 calls no cogo code.
3. Strategy: cogo keeps the fiber instrumentation, but TSan builds force a
   single worker (cogo_scheduler_start clamps to 1) - no migration, no crash.
   Plain builds keep the real thread pool. Revisit when the runtime is fixed.
4. Without the fiber API (M4-era), the SEGV/"nested bug" hits whenever an
   interceptor unwinds across a coroutine jump boundary: timer tick +
   malloc (diag_t5), spsc burst, sync unlock paths. That is why those suites
   could not run under TSan before M5.
