# 缺陷：cogo_mutex_lock_for / lock_until 是陈旧 EUNSUPPORTED 桩——timer 模块已具备所需机制但从未接线

- 日期：2026-12-16
- 提出方：白盒测试会话（W 系用例 W-11，WHITEBOX.md）
- 严重度：**中（公开 API 契约违约）**
- 复现平台：x86_64（clang -O2）+ ARM64 板（aarch64-none-linux-gnu, -static），结果一致
- 复现用例：tests/unit/unit_sync.c `wb_mutex_lock_for`（cases=21 failed=1 唯一红项）

## 现象

`cogo_mutex_lock_for(&m, 20ms)` 在协程内调用，返回 **12 = COGO_EUNSUPPORTED**，
无论持锁方 60ms 后释放（应得 COGO_ETIMEDOUT）还是 300ms 宽限（应得 COGO_OK）。

- include/cogo/sync.h 契约：「[ANY] Lock with a deadline. Returns COGO_OK on
  success, **COGO_ETIMEDOUT** if the deadline expires first」——无 EUNSUPPORTED 字样。
- src/cogo/sync.c 实现体（两处同构）：

```c
cogo_result cogo_mutex_lock_for(cogo_mutex *m, cogo_us dur)
{
    /* Stub: requires timer integration (timer module pending). */
    (void)m; (void)dur;
    return COGO_EUNSUPPORTED;
}
```

「timer module pending」注释已陈旧：m14d 已给 chan deadlines 实装了
`cogo_timer_arm_wake` + suspend 路径（cogo_chan_push_until/pop_until 全绿），
同一机制可直接服务 mutex 的 lock_for/lock_until。

## 白盒证据

- unit_sync `wb_mutex_lock_for`（x86 与 ARM64 双平台）：
  `:636 (cogo_result)atomic_load(&g_ret) == COGO_ETIMEDOUT (a=12, b=6)`
  `:637 atomic_load(&g_val) == COGO_OK (a=12, b=0)`
  —— 12 = config.h 的 COGO_EUNSUPPORTED；两次尝试（20ms 抢占 60ms 持锁 / 300ms 等 60ms 释放）均返回 12。
- 其余同步原语的取消/竞态用例（wb_mutex_lock_canceled、wb_cond_wait_canceled、
  wb_once_race_8、wb_wg_go_with、wb_rwmutex_chain）全绿——问题严格限定在
  lock_for/lock_until 两个函数。

## 修复方向（phase 2）

按 chan deadline 的同构路径实装：arm_wake 一个自身唤醒条目 → 尝试 mu_lock →
失败则 suspend（wake 条目保证 ETIMEDOUT 时被唤醒）→ 唤醒后区分
COGO_OK / COGO_ETIMEDOUT。OS 线程路径保持 EUNSUPPORTED 并锁进 sync.h 契约注释
（与既有 m14d 语义一致），头文件需补注「仅协程上下文」。

## 回归口径

unit_sync 全绿（x86 + ARM64）；wb_mutex_lock_for 的两个断言转绿且无回归。

## 处置（维护会话，已解决）

- 修复提交 **a40c787**（「fix(sync): implement mutex lock_for/until via timer wake; publish suspend tokens before park」）。
- 实现：`cogo_mutex_lock_for` → `cogo_mutex_lock_until`，协程内按 chan deadline 同构路径（`cogo_timer_arm_wake` + suspend + 区分 OK/ETIMEDOUT）；`duration_us == COGO_NO_DEADLINE` 走 `cogo_mutex_lock`。OS 线程路径保持 EUNSUPPORTED（sync.h 契约注释已写明「Coroutine-only: from a plain OS thread these return COGO_EUNSUPPORTED」）。
- 回归：unit_sync `wb_mutex_lock_for` 转绿（x86 gcc/clang + ARM64 板 + Windows MSVC/mingw/zig，31/277）。
