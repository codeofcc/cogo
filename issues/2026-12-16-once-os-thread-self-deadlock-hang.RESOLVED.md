# once: OS-thread self-deadlock hangs instead of returning COGO_EINTERNAL

- Date: 2026-12-16
- Component: src/cogo/sync.c (`cogo_once_run`)
- Severity: hang (worse than a crash — no diagnostic at all)
- Status: FIXED same day (commit with this issue)

## Contract

`sync.h`: "COGO_EINTERNAL if init itself tried to take a lock that leads back
to this once (self-deadlock) - detected, not hung."

## Discovery

Boundary probe (fork + alarm): init function re-enters the same `cogo_once`
from a plain OS thread. The probe hung and had to be killed by SIGALRM.

## Root cause

The coroutine path already detected re-entry by comparing the recorded runner
task id with the caller's. But the runner record uses `runner_task = 0` as the
sentinel for "an OS thread is running it", and the check
`runner != 0 && runner == me.task_id` therefore *skipped* the OS case
entirely: an OS-thread re-entry fell through to the global-condvar wait,
waiting for itself to finish. Classic swallowed-condition bug — the defensive
sentinel silently disabled the check.

## Fix

- `once_runner` records the runner's OS thread id too (`runner_os`).
- New `once_is_self_run(o, me)`: coroutine path compares task ids, OS path
  compares `cogo_os_tid_equal(runner_os, tid_self())`.
- `cogo_once_run` uses it for both paths.

## Verification

Probe now returns `COGO_EINTERNAL` (13) immediately on the OS-thread path;
coroutine path unchanged. Unit case `b_once_contracts` (tests/unit/unit_boundary.c)
keeps both paths covered.

## 处置（维护会话，已解决）

- 已在 **3f0cd42**（「fix(sync): OS-thread once self-deadlock detected; hot paths go [RAW]」）落地：`once_runner` 记录 `runner_os`，`once_is_self_run()` 双路径（协程比 task id、OS 线程比 `cogo_os_tid_equal`），`cogo_once_run` 两路径统一检测，自死锁立即返回 `COGO_EINTERNAL`。
- 回归：unit_boundary `b_once_contracts` 锁两路径；全平台矩阵（Linux x64/arm64、Win x64/arm64）全绿（2d2098f）。
